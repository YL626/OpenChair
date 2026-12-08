# Dynamic Controls SHARK: controller reference (S7, issue #35)

**Status: PROPOSED first controller. Not approved, not hardware-verified, and automatic LIVE diagnosis is disabled.**

The registry entry (`OC_CTRL_ID_SHARK`, table revision 1) has `doc_status = PROPOSED` and `timing_status = NONE`. With timing NONE it has no capture profile, so it cannot be used to capture and can never yield DIAGNOSED. Manual entry offers no text as documented until the team (Kacper) approves the DOCUMENTED status.

The eleven mappings and their printed pages have been **confirmed by an independent visual review** of the manufacturer documents. That review confirms the documentation only. It does not confirm timing, firmware applicability or physical behaviour.

## Sources

| # | Document | Revision | Used for |
|---|---|---|---|
| 1 | *SHARK Quick Start Guide* (`Shark-Quick-Start-Guide-Issue-1.pdf`) | Issue 1, December 2011 | flash-code table pp.22-27; "Fault Indicator LED" pp.8, 22 |
| 2 | *DK-REMD/REMDB Installation Manual*, GBK80258 (`shark-remd_db-installation-manual-iss3.pdf`) | Issue 3, July 2010 | remote models and applications p.6; keypad layout and fault indicator p.7; count-coded flashes §2.9 p.16 |
| 3 | *SHARK Power Module Installation Manual*, GBK80262 (`SHARK-PMA_PMB_PMC-Installation-Manual-Iss-7.pdf`) | Issue 7, August 2014 | repeating flash sequence separated by a pause, and primary fault categories, §6.4 p.75; HHP sub-codes pp.76-77 |

- **Location.** All three are under `https://dynamiccontrols.com/wp-content/uploads/2025/09/`.
- **Source 1.** Retrieved 2026-12-02, SHA-256 `7717c46cac09641f873f4615be6cc16eed64773d4fcbf5c3fd6b968351bc17a2`.
- **Sources 2-3.** Reviewed externally; not downloaded in the S7 implementation session, so no checksum is recorded.
- **Copyright.** The documents are copyright Dynamic Controls. Neither the PDFs nor their text are committed, only citations and short category names.

## Controller and indicator

- **Power modules:** DK-PMA, DK-PMB, DK-PMC (source 3).
- **Initial candidate remote family:** DK-REMD/REMDB (source 2, p.6).
  - These are documented model candidates; none is individually hardware-validated.
  - Hardware and firmware revision applicability is not documented.

  | Remote | Functions |
  |---|---|
  | DK-REMD01 / DK-REMD01B | drive only |
  | DK-REMD11 / DK-REMD11B | drive and seat actuators |
  | DK-REMD21 / DK-REMD21B | drive, seat actuators and lighting |
  | DK-REMD31 / DK-REMD31B | drive and lighting |

- **Optical target:** the dedicated red, wrench-shaped fault indicator on the DK-REMD/REMDB keypad (source 2, p.7). Source 1 calls it the "Fault Indicator LED" (pp.8, 22).
  - Other keypad signals are **not** flash codes: the battery gauge's Drive Inhibit indication, the lock and charge-inhibit chases, and the speedometer flashing for OONAPU (source 1, pp.8, 22, 28).

## Optical protocol (documented)

- **Encoding.** One group of N short flashes, followed by a pause (source 1, p.22; source 2, §2.9 p.16). Valid documented counts are 1-11, as patterns `[1]`-`[11]`.
- **Multiple groups** are not a documented SHARK code. A multi-group observation therefore returns UNKNOWN_PATTERN, because lookup is exact.
- **Repetition** is documented: a repeating sequence of flashes separated by a pause (source 3, §6.4 p.75). This matters because `oc_flash` needs two consecutive identical cycles.
- **Sub-codes.** Detailed sub-codes need manufacturer programming equipment (HHP/Wizard) and cannot be inferred from the visible count (source 1, p.22; source 3, pp.76-77). Every entry is therefore a **CATEGORY**, never a sub-code.
- **No flashes.** Seeing no flashes is never treated as proof that the wheelchair is fault-free. In OpenChair an attempt without a recognised pattern ends as a rejection (for example `TIMEOUT_NO_SIGNAL`, RETRY) or UNKNOWN_PATTERN, never as "no fault".

## Primary codes

| Pattern | Category (as printed, source 1) | OpenChair registry text | Printed page (source 1) |
|---|---|---|---|
| [1] | User | User | p.22 |
| [2] | Battery | Battery | p.22 |
| [3] | Motor 1 | Motor 1 | p.23 |
| [4] | Motor 2 | Motor 2 | p.23 |
| [5] | Park brake 1 | Park brake 1 | p.24 |
| [6] | Park brake 2 | Park brake 2 | p.24 |
| [7] | Remote | Remote (+ documented note) | p.26 |
| [8] | Power module | Power module | p.26 |
| [9] | Communication | Communication | pp.26-27 |
| [10] | Internal fault (source 3: "Unknown Fault") | **Unspecified controller fault** (conservative wording) | p.27; source 3 §6.4 p.75 |
| [11] | Wrong remote | Wrong remote | p.27 |

- **Code 7** can also be a start-up safety check (power button held more than 4 s while powering up), not a malfunction (source 1, p.26). This is stored as the entry's note.
- **All codes** are fault categories, not root-cause diagnoses. No repair instructions are stored.
- **Proposed UI wordings.** The independent review proposed more descriptive wordings for the UI, such as "Battery voltage outside permitted range". They are **not** in the registry yet: the registry holds only the printed category, plus the conservative wording for code 10. Display wording is for S9 and team review.

## Cross-check of the S7.1 implementation (2026-12-02)

- All eleven pattern-to-category mappings in `src/oc_ctrl.c` agreed with the independent findings, including the 3/4 and 5/6 pairings first inferred from text order.
- Corrected:
  - code 10 text changed to "Unspecified controller fault", with a note citing both printed terms;
  - codes 5-6 citation changed from "p.24-25" to "p.24";
  - power modules changed from "DK-PM(x)" to DK-PMA/PMB/PMC, and the eight DK-REMD/REMDB candidates added;
  - LED changed to the dedicated red wrench-shaped indicator;
  - sources 2 and 3 added;
  - repetition is now documented rather than an open question.
- Revision 1 was edited in place because it had never been released or persisted. Any change after release requires a new `table_rev`.

## Remaining unknowns (never fabricate)

- Flash on-time and tolerance.
- Inter-flash gap and tolerance.
- Inter-cycle pause and tolerance.
- A group-gap band, which `oc_flash_cfg_check` requires even for one-group patterns; it must lie between the inter-flash gap and the pause.
- Exact hardware and firmware revision applicability.
- Optical isolation of the wrench indicator from neighbouring LEDs (shroud, #38).
- Actual sampling and decoding accuracy on the Pi (#11, #41).
- Device position and optical calibration (#12, #38).

## Steps before automatic LIVE diagnosis

1. The team approves DOCUMENTED, which needs Kacper's review.
2. Timing bands are measured on a real SHARK remote with known ground truth and recorded as PROVISIONAL with an evidence reference, then VALIDATED.
3. Device calibration is validated.
4. A new table revision is released if anything changes.

Until then a LIVE exact match is at most `UNVALIDATED_MATCH`. No hardware purchase is planned.
