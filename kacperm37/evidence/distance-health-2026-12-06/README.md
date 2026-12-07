# LIVE replay of the distance hardware-health classifier (2026-12-06)

Runs `oc_distance_health` (`include/oc_distance.h`, `docs/vl6180x.md` §3 "Hardware health") over every per-sample LIVE distance record from the 2026-12-03 Pi session (`evidence/m3/pi-2026-12-03`). This is a **replay on the host**: the samples are LIVE, the classification ran on x86. It shows how the classifier labels real sensor output. It does not show that the classifier detects real faults: those runs contain none.

`classify-output.txt` is the raw, unedited output.

Result: 3,639 samples, **0 FAULT, 0 rejected**, 3,319 MEASURED, 320 NO_RANGE. Every range error is code 7, NO_CONVERGE: the sensor's report when nothing is in front of it.

| Source | Samples | MEASURED | NO_RANGE | FAULT |
|---|---|---|---|---|
| probe CSVs `02`, `03*`, `04a` | 1,650 | 1,642 | 8 | 0 |
| LIVE capture store (copy) | 1,989 | 1,677 | 312 | 0 |

`04b-no-target` kept only its summary line (`status RANGE_ERR=50`, `range_err NO_CONVERGE=50`), not per-sample rows, so it isn't in the table.

## Reproduce (from the repository root)

```sh
cc -std=c23 -Wall -Wextra -Werror -Iinclude kacperm37/evidence/distance-health-2026-12-06/classify.c \
   src/oc_distance.c src/oc_vl6180x.c src/oc_sample.c -o /tmp/classify
for f in evidence/m3/pi-2026-12-03/02-readback.csv evidence/m3/pi-2026-12-03/03*.csv \
         evidence/m3/pi-2026-12-03/04a-moving.csv; do /tmp/classify probe "$f"; done

# The store: work on a COPY. Opening a store runs recovery, which may write to it.
cp -a evidence/m3/pi-2026-12-03/openchair-capture /tmp/cap
cc -std=c23 -Iinclude -Isrc kacperm37/evidence/distance-health-2026-12-06/dump_aux.c src/oc_store.c \
   src/oc_store_format.c src/crc32.c src/oc_capture_fmt.c src/oc_sample.c -o /tmp/dump_aux
/tmp/dump_aux /tmp/cap > /tmp/samples_aux.csv
/tmp/classify store /tmp/samples_aux.csv
```

The segment checksums in the output show that the originals were unchanged after the run.
