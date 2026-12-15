# Virtio GNSS

`UML::GnssDevice` is the host end of the guest's Kernarium GNSS receiver
(local experimental Virtio device ID 65534) over the common vhost-user
transport. The guest kernel driver (`drivers/gnss/kernarium.c` in
[kernel/common](../../../kernel/common/README.md)) registers `/dev/gnssN` of
type NMEA for Android's GNSS HAL and `gpsd`. The device carries fixes only (no
satellites), and host location reaches the guest only through it.

## Wire contract

Version 1 defines no feature bits, no configuration space, and two queues:

- Queue 0 (receive): the device fills guest buffers with the NMEA byte stream.
- Queue 1 (control): the driver sends `{le32 version = 1; le32 power}` (1 on,
  0 off); messages of another size or version are ignored.

The receiver is powered from first open to last close of `/dev/gnssN` and
powered off on guest reset. Nothing is sent while off; buffers arriving at the
driver while closed are dropped.

## The epoch

While powered, the device emits one epoch every period (1 s) and immediately
when the host reports or clears a fix (restarting the period). Each epoch is
six CR-LF-terminated sentences of talker `GN` in order: `GGA`, `RMC`, `GSA`,
`GST`, `VTG`, and proprietary `$PKRNF`. Unknown fields are empty, never zero.
Fresh fixes carry their own UTC time; held repeats and no-fix epochs carry the
epoch time, with fix-bearing epochs strictly monotonic at 0.01 s resolution
(`nmea_writer.hpp`).

| | precise | approximate | no fix |
|---|---|---|---|
| GGA quality | 1 | 6 | 0 |
| RMC status / mode | `A` / `A` | `A` / `E` | `V` / `N` |
| GSA fix type | 3 with altitude, else 2 | 2 | 1 |
| PKRNF class | `P` | `A` | `N` |

Approximate fixes represent iOS reduced-accuracy locations. `GGA` carries MSL
altitude and geoid separation; `GST` carries radial horizontal accuracy divided
by `sqrt(2)` per axis and vertical accuracy; satellite count and dilutions are
empty. `$PKRNF,<class>,<hacc>,<vacc>,<sacc>,<cacc>` carries the fix class and
horizontal, vertical, speed and course accuracies (m, m, m/s, deg).

## Holding a fix

Silence from a live host session means unchanged: the device holds and repeats
the newest fix until cleared via `Endpoint::clear()`, powered off, or expired
by monotonic hold limits (`fix.hpp`: stationary fixes held up to 20 min with
linear horizontal-accuracy widening after 10 s for precise fixes; moving
precise fixes held 10 s). After expiry or withdrawal the epoch reports no fix.

Withdrawal, expiry and power-off are enforced at receive-buffer delivery:
unsent bytes of a withdrawn or expired fix epoch are dropped, and a partially
delivered epoch is closed with a class-`N` `$PKRNF` sentence before the next
epoch begins.

## Host side

```cpp
auto started = uml::gnss::makeInProcessService();
// started.service goes to the guest as virtio_uml.device=<name>:65534
started.endpoint->setPowerObserver([](bool on) { /* start or stop locating */ });
started.endpoint->report(fix);   // any thread
```

The power observer runs on the device thread and must return promptly.
`makeInProcessService` accepts any `FixSource`; `UML::GnssSyntheticSource`
backs the launcher's `--location` (`fixed:`, `approximate:`, `route:`).
Test-only launchers (`uml-darwin-gnss-test`, `uml-darwin-android17-gnss-test`,
not linked by products) add `silent:` and `interrupted:` (`test_source.hpp`).

## Suspend

Guest suspend disables the rings: receive buffers wait and receive the newest
epoch after resume, while the control queue retains pending power messages
(`keepsRequestsOnDisabledRing()`). The guest driver is not a wake source. If a
self-suspended guest consumes no bytes of an epoch for a full period, the
device invokes the endpoint's wake hook once per period (`uml_emulator_wake`);
a host-quiesced guest stays suspended until resumed by the host.

## Testing

`ctest -R '^(gnss|virtio-gnss)'` and `gnss-hal-interrupted` (unit);
`guest-gnss-receiver`, `guest-gnss-holds-fix`, and opt-in
`android-gnss-listener` (integration).
