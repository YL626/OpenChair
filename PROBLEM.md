# Problem memo -- OpenChair (Kacper Mazur, Alan De Lira)

## The user
Powered (motorized) wheelchair users who experience controller faults, particularly those whose controllers report faults through diagnostic LED blink patterns, along with the caregivers and technicians who help them.

## The problem
Wheelchairs are vehicles of freedom, independence, and life for those with mobility issues. Powered wheelchairs, especially when used around the clock and in various conditions, are prone to faults. Some controllers report a fault as a flashing diagnostic LED, and the meaning of the flash pattern may be buried in a manual. OpenChair reads the existing diagnostic LED flash sequence and translates verified, controller-specific codes into a short, understandable explanation. If the pattern is unclear or unrecognized, it says so and offers retry or manual code entry instead of guessing.

## Why a device
OpenChair does not plug into the wheelchair. It reads the LED with non-contact optical sensing and uses a proximity sensor to confirm it is positioned correctly. A dedicated sensing device is intended to provide repeatable measurements through controlled sensor geometry, a defined sampling rate, and a placement check before readings are accepted. It is designed to work fully offline, with no network, cloud service, or phone required. A rechargeable internal battery is a design goal, not yet an implemented feature; development and soak testing use an external supply.

## The sensors

Sensor A:
- ALS-PT19 optical sensor
- Purpose: capture wheelchair diagnostic LED brightness over time
- Analog output connects to channel A0 of an ADS1115 16-bit I²C ADC (default address 0x48)

Sensor B:
- VL6180X time-of-flight proximity/distance sensor
- I²C address 0x29
- Purpose: verify sensor placement and detect movement during capture

Sensor cooperation:
- Optical readings are not accepted independently
- Distance/stability measurements participate in capture validation
- The optical reading must pass distance/position validation before automatic diagnosis is accepted
- Unstable or invalid positioning causes the optical capture to be rejected or retried
- The final diagnostic decision therefore depends on both sensors

## The mechanisms
Selected and agreed by both partners (DESIGN.md §2); both are implemented in C.

- **E, multi-process architecture.** Each sensor reader runs in its own process. A hub aggregates their samples over `AF_UNIX` sockets, and a supervisor detects crashes and hangs, reports degraded operation and restarts failed processes. A hung ADC read or a crashed reader must not freeze the screen or remove manual entry.
- **D, custom storage layer.** `oc_store` is an append-only, CRC-checked segment log with explicit batching and fsync rules and crash recovery. Fault history and diagnostic results must survive an unattended device losing power, and logs must not fill the SD card.

## The risk
The primary technical risk is reliably detecting a diagnostic LED flash sequence under variable LED brightness, sensor positioning, ambient lighting, and flash timing. The software must reject an uncertain reading rather than force a diagnosis. Controller compatibility is a limitation: OpenChair cannot support every wheelchair brand, so we will explicitly define supported controller models using only verified documentation.

## Scope as built (M5)
Implemented: both LIVE sensor readers, the supervised four-process system, crash-consistent storage, optical decoding with position-gated capture, controller lookup, manual entry, history, and the physical PiTFT interface. On the Raspberry Pi we have run both live sensors with placement checks, recovery from killed processes, storage recovery and the physical UI (EVALUATION.md labels each result). **Not achieved:** no controller's flash timing has been verified, so automatic diagnosis on live input is disabled. The one candidate table (Dynamic Controls SHARK) is only proposed, and no wheelchair or LED has been decoded. Automatic reading depends on documented controller timing, optical calibration and physical validation. No user trial has taken place.
