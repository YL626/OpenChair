# Stage 2C on the Pi: PiTFT display, buttons and the fixed-target rehearsal

Run these on the Raspberry Pi as the `openchair` user, in
`/home/openchair/OpenChair-integration`. Every command is a single line with
plain ASCII quotes, so it can be pasted from a phone. Paths contain no spaces.

**Verified on the Pi (2026-12-07, Alan):** fb1 = ili9341drmfb, 320x240, RGB565
(11/5, 5/6, 0/5), stride 640, smem 155648; buttons left to right = GPIO17, 22, 23, 27
on gpiochip0, active-low with pull-up, mapped UP, DOWN, ENTER, BACK (`--ui pitft`);
integrated UI checklist 9/9. Display finding: after boot the SPI connector was
`disabled` and the panel stayed white although writes succeeded; oc_fbdev_open now
re-applies the mode and unblanks (`UI_DEVICES ... activate_rc= unblank_rc=`), to be
confirmed after a cold boot on the released build. Do not map the console onto fb1
(`con2fbmap`): it would draw over the UI and blank it. The host tests
(`make test-ui`, which includes `test_pitft`) use a memfd in place of the
framebuffer and a fake GPIO seam. They are not hardware evidence.

**Power off before any wiring change.** GPIO is 3.3 V only.

What OpenChair needs, and how each item is verified:

| Item | Assumed? | Verified by |
|---|---|---|
| fb device, size, bpp, stride, channel layout | no: validated at startup and refused if unsupported | step 3 (`pitft_probe info`) |
| text visible, correct orientation | no | step 4 (photo) |
| GPIO chip, line offsets, physical order | no: `OC_UI_GPIO` has no default | step 5 (`gpioinfo`, `gpiomon`) |
| polarity (active-low?) and pull-up | no | step 5 (`gpioget`) |
| device access without root | no | step 2 |

## 0. Variables used below

```
cd /home/openchair/OpenChair-integration
EV=/home/openchair/oc-stage2c-$(date +%Y%m%d-%H%M%S); mkdir -m 700 $EV; echo $EV
```

`GPIO` is set in step 5, only after the mapping has been verified.

## 1. Get the Stage 2C build and confirm the commit

Check that no OpenChair is running and that the worktree is clean. The first
command must print nothing. The second must show no modified tracked files.

```
pgrep -a openchair; systemctl is-active openchair 2>/dev/null
git status --short
git fetch origin && git checkout --detach origin/YL626-integration && git rev-parse HEAD | tee $EV/commit.txt
```

The printed commit must equal the Stage 2C commit announced on PR #61.

```
uname -a > $EV/environment.txt; gcc --version | head -1 >> $EV/environment.txt; make --version | head -1 >> $EV/environment.txt; cat /etc/debian_version >> $EV/environment.txt; cat $EV/environment.txt
```

## 2. Device access as `openchair` (no sudo)

```
id; ls -l /dev/fb1 /dev/gpiochip0 /dev/i2c-1; test -w /dev/fb1 && test -w /dev/gpiochip0 && test -w /dev/i2c-1 && echo ACCESS_OK
```

Expected: `ACCESS_OK`. Never chmod the devices and never run OpenChair with
sudo.

## 3. Framebuffer metadata (read-only)

```
make probe-pitft && ./build/plain/pitft_probe info /dev/fb1 | tee $EV/fbinfo.txt
```

Expected: `FBLAYOUT rc=0 ... xres=320 yres=240 ... bpp=16 line=640`. The
`red=/green=/blue=` line shows whether the driver reports RGB565. If
`FBLAYOUT rc` is not 0, OpenChair would refuse this framebuffer. Send me the
whole file.

Check whether the Linux console is drawn on the PiTFT, because it would write
over the UI:

```
cat /proc/fb; tr ' ' '\n' < /proc/cmdline | grep -i fbcon; cat /sys/class/graphics/fb1/name
```

## 4. Test screen (photo)

```
./build/plain/pitft_probe draw /dev/fb1 30 | tee $EV/fbdraw.txt
```

Expected on the PiTFT for 30 s:

- row 0: a blue title bar reading `OpenChair PiTFT`
- row 1: a ruler `12345678901234567890` filling the width
- row 2: a white bar reading `> inverse (select)`
- row 3: a red bar reading `[FAIL] alert row`
- below those: letters and digits, with `row 9 (bottom)` at the bottom

Take a photo. Report:

- the text is upright and not mirrored;
- all 20 ruler characters are visible;
- the colours are right (if red and blue are swapped, the channel order differs);
- whether a console cursor or login text appears on top.

## 5. GPIO lines, physical order, polarity

If `gpioinfo` is missing, run `sudo apt install -y gpiod` (the libgpiod v2
tools).

```
gpioinfo GPIO17 GPIO22 GPIO23 GPIO27 | tee $EV/gpioinfo.txt
```

Expected: each line printed with its chip and offset, for example
`gpiochip0 17 "GPIO17" input`, and not marked `[used]` by another consumer. If
one is marked used (for example by a gpio-keys overlay), stop and send the
output. Use the printed chip and offsets below.

Find which physical button is on which line. Press each button once, from
left to right with the screen upright, then press Ctrl-C:

```
gpiomon -c gpiochip0 -b pull-up -e both 17 22 23 27 | tee $EV/gpiomon-order.txt
```

Write down the physical-position-to-offset mapping. Then check polarity: run
the first command with no button pressed, and the second while holding one
button.

```
gpioget -c gpiochip0 -b pull-up 17 22 23 27 | tee $EV/gpioget-released.txt
gpioget -c gpiochip0 -b pull-up 17 22 23 27 | tee $EV/gpioget-one-held.txt
```

If a released button reads `active` and the held one reads `inactive`, the
buttons pull to ground and are **active-low with pull-up**.

Choose the logical mapping. CLAUDE.md says to use three switches for
UP/DOWN/ENTER. The fourth switch stays unassigned unless you decide on BACK
(then use `--ui pitft` and add `,BACK=N`). Set the variable, using your
verified offsets in place of A, B and C:

```
GPIO=/dev/gpiochip0:UP=17,DOWN=22,ENTER=23,BACK=27:active-low:pull-up
```

Confirm the mapping through OpenChair's own adapter and debounce. Press UP,
DOWN and ENTER once each. Then hold ENTER for 3 s and release it (expect a
single press, no repeat). Then press two buttons together.

```
./build/plain/pitft_probe buttons $GPIO 40 | tee $EV/buttons.txt
```

Expected: one `PRESS ... button=UP|DOWN|ENTER` line per physical press, the
held ENTER counted once, and `BUTTONS_END rc=0`. Send the file. Its `bounces=`
count is the first measurement of switch bounce at the 30 ms debounce.

## 6. Native build and targeted tests on the Pi

```
make 2>&1 | tail -3; make test-ui 2>&1 | tee $EV/test-ui.txt | tail -8; echo test-ui=$?
make build/plain/test_role_args >/dev/null && ./build/plain/test_role_args | tee $EV/test-role-args.txt
make test-soaktools > $EV/test-soaktools.txt 2>&1; echo test-soaktools=$?; tail -3 $EV/test-soaktools.txt
```

Expected: every line `all passed` and `OK`. A failure is evidence too: keep
the file and send it.

## 7. Launch OpenChair on the PiTFT (10 min, LIVE, supervised)

This is a controlled interactive test, so `--lifetime-ms` is allowed here.
It is never used for deployment or the soak. Put the fixed target in front of
the VL6180X with steady room light.

```
RUN=$(mktemp -d /home/openchair/oc-ui.XXXXXX); mkdir -m 700 $RUN/runtime $RUN/logs $RUN/store; echo $RUN
```

```
./build/plain/openchair --role supervisor --input live --i2c-dev /dev/i2c-1 --runtime-dir $RUN/runtime --log-dir $RUN/logs --store-dir $RUN/store --hb-log-ms 5000 --child-stat-ms 5000 --lifetime-ms 600000 --ui pitft --ui-fb /dev/fb1 --ui-gpio $GPIO > $RUN/stdout.log 2> $RUN/stderr.log &
```

```
sleep 5; grep -E "UI_DEVICES|UI_START|UI_FAIL" $RUN/stdout.log; grep -E "STARTUP_COMPLETE|SYSTEM_STATE" $RUN/logs/* | tail -2
```

Expected: `UI_DEVICES fb=/dev/fb1 ... gpio=...`, `UI_START mode=pitft`, no
`UI_FAIL`, and `SYSTEM_STATE ... service=ok`. The PiTFT shows the OpenChair
main menu: Diagnose, Manual lookup, History, Status, Controller.

## 8. Navigate with the buttons

- UP/DOWN move the `>` marker and the highlight. ENTER selects. Each screen has a `Back` item.
- Open **Status**. Light, Distance and Store should match the log (`valid_l=1 valid_d=1` with the target in place). Remove the target: Distance changes within a few seconds. Put it back.
- Open **Diagnose**. With a LIVE origin, automatic reading is unavailable ("Automatic reading unavailable..."). That is correct: automatic LIVE diagnosis stays disabled and SHARK stays PROPOSED.

## 9. Manual lookup, persistence, history

- Main, **Controller**: select the SHARK (PROPOSED) table.
- Main, **Manual lookup**: pick a code and press ENTER. The result screen title is `MANUAL ENTRY`, it shows the code, says `Table not approved: no meaning shown` (PROPOSED table), and shows `Saved.`
- Main, **History**: the entry is listed first.

```
grep -E "DIAGRESULT" $RUN/stdout.log | tail -3
```

Expected: `DIAGRESULT ... method=MANUAL ... saved=1` (or the equivalent saved
field).

## 10. Recovery with the UI active

Expected after the hub kill: the screen redraws within about 1-30 s
(restart backoff), and a second `UI_START` with no `UI_FAIL`. After the light
kill, the UI stays responsive throughout.

```
kill -KILL $(pgrep -f -- '--role hub'); sleep 20; grep -cE "^UI_START mode=pitft" $RUN/stdout.log; grep -E "UI_FAIL" $RUN/stdout.log
kill -KILL $(pgrep -f -- '--role light'); sleep 15; grep -E "SYSTEM_STATE" $RUN/logs/* | tail -1
```

Held-at-start check: hold ENTER, kill the hub, and keep holding until the
screen comes back. Releasing must not select anything, and the next real press
works.

## 11. Orderly end, then restart and history readback

Wait for the 10 minutes to end, or end it now with
`kill -TERM $(pgrep -f -- '--role supervisor')`. Then:

```
wait; grep -E "STORE_CLOSE|SUMMARY role=supervisor" $RUN/stdout.log | tail -2; grep -E "STORAGE_FINAL|SUPERVISOR_STOP" $RUN/logs/* | tail -2
```

Expected: `STORE_CLOSE rc=0 diag_saved=1 ...` and `STORAGE_FINAL ... status=closed final_heartbeat=1`
from the same `inst=`, then `SUPERVISOR_STOP ... exit=0 shutdown=clean`.
Restart against the same store for 60 s:

```
./build/plain/openchair --role supervisor --input live --i2c-dev /dev/i2c-1 --runtime-dir $RUN/runtime --log-dir $RUN/logs --store-dir $RUN/store --hb-log-ms 5000 --child-stat-ms 5000 --lifetime-ms 60000 --ui pitft --ui-fb /dev/fb1 --ui-gpio $GPIO > $RUN/stdout2.log 2> $RUN/stderr2.log; grep -E "DIAGHIST" $RUN/stdout2.log | head -3
```

Expected: `DIAGHIST ... valid=1`, and the manual entry under History on the
PiTFT.

## 12. Offline operation

The application opens no network sockets. Run this during step 7; it should
print `NO_SOCKETS`:

```
sudo ss -tunap | grep -i openchair || echo NO_SOCKETS
```

For a physical offline demonstration, do it only with physical access to the
Pi, because this takes Wi-Fi down for 5 min and drops SSH. While the network
is down, use the buttons. Afterwards, check that the logs show no gap.

```
sudo -v; sudo nohup sh -c 'ip link set wlan0 down; sleep 300; ip link set wlan0 up' > /dev/null 2>&1 &
```

## 13. Save the evidence

```
cp -a $RUN $EV/; cd /home/openchair && tar czf $EV.tar.gz $(basename $EV) && sha256sum $EV.tar.gz | tee $EV.tar.gz.sha256
```

Also save the photos from steps 4 and 7-10.

## 14. Fixed-target LIVE rehearsal (1 h, after steps 1-13 pass)

Prerequisites: a clean worktree at the Stage 2C commit, the ordinary service
not running, and the target fixed at a measured distance. Measure the
target-to-sensor distance with a ruler and record it in `$EV/target.txt`.
Use steady room light.

```
make release 2>&1 | tail -12
mkdir -m 700 /home/openchair/ocr /home/openchair/ocr-runs
printf '%s\n' "OC_EXE=/home/openchair/OpenChair-integration/build/release/plain/openchair" "OC_INPUT=live" "OC_I2C_DEV=/dev/i2c-1" "OC_RUNTIME_DIR=/home/openchair/ocr/run" "OC_LOG_DIR=/home/openchair/ocr/log" "OC_STORE_DIR=/home/openchair/ocr/store" "OC_LOCK=/home/openchair/ocr/openchair.lock" "OC_HB_LOG_MS=60000" "OC_CHILD_STAT_MS=60000" "OC_UI=pitft" "OC_UI_FB=/dev/fb1" "OC_UI_GPIO=$GPIO" > /home/openchair/ocr/rehearsal.env; cat /home/openchair/ocr/rehearsal.env
```

Check that `BUILDINFO` printed by `make release` shows `dirty=0`. Start the
1 h rehearsal: faults at 10, 25, 40 and 50 min are light SIGKILL, distance
SIGKILL, light SIGSTOP and hub SIGKILL.

```
du -sb /home/openchair/ocr > $EV/rehearsal-du-before.txt; setsid nohup python3 tools/soak/ocsoak.py start --env /home/openchair/ocr/rehearsal.env --run-dir /home/openchair/ocr-runs/reh1 --rehearsal --workload fixed-target > /home/openchair/ocr-runs/reh1.runner.log 2>&1 &
```

During the run, the PiTFT must keep working: try the buttons after each fault.
Do not touch the target. Progress:

```
tail -3 /home/openchair/ocr-runs/reh1.runner.log; grep -E "SYSTEM_STATE" /home/openchair/ocr-runs/reh1/app-log/* | tail -1
```

After it finishes (about 62 min):

```
du -sb /home/openchair/ocr /home/openchair/ocr-runs/reh1 > $EV/rehearsal-du-after.txt; python3 tools/soak/soak_verdict.py /home/openchair/ocr-runs/reh1 | tee $EV/rehearsal-verdict.txt | tail -40
grep '"DISK"' /home/openchair/ocr-runs/reh1/raw/runner.jsonl | tail -2 > $EV/rehearsal-disk.txt; cat $EV/rehearsal-disk.txt
```

Send `rehearsal-verdict.txt`, the two `du` files and `rehearsal-disk.txt`.
The measured growth in bytes per hour of the run directory plus the store,
with margin, becomes `--expected-bytes-per-hour` for the graded run. It is
never the 8 MiB/h placeholder. The verdict is always `REHEARSAL-...`: a
rehearsal is never a graded run.

## Not in this file

The graded 48 h soak is not authorized yet (IMPLEMENTATION_NOTES section 27,
gate E). It needs final acceptance review, the outer-restarter decision and
the measured storage rate first.
