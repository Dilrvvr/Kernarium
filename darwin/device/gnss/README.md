# Virtio GNSS

`UML::GnssDevice` is the host end of the guest's Kernarium GNSS receiver, a
local experimental Virtio device (ID 65534, the backwards-growing ID after the
battery's 65535). The guest kernel registers it in Linux's GNSS class, so the
guest sees `/dev/gnssN` of type NMEA, which Android's GNSS HAL and gpsd read as
they read any receiver. The device carries fixes only: there are no satellites
to report, and the host's location never reaches the guest except through it.
It reuses the common vhost-user transport and builds on it alone.

The guest driver is `drivers/gnss/kernarium.c` in the shared kernel series
([kernel/common](../../../kernel/common/README.md)).

## Layout

| File | Owns |
|---|---|
| `protocol.hpp` | the device ID, the queues and the control message |
| `fix.hpp` | one position, its hold limits, and the fix source a test or the launcher supplies |
| `nmea_writer.{hpp,cpp}` | fix to sentences: the epoch |
| `virtio_gnss_device.{hpp,cpp}` | the `VhostUserDevice`: power, the epoch timer, delivery |
| `endpoint.{hpp,cpp}` | the thread-safe host side: `report`, `clear`, the power observer, the wake hook, and the kqueue the transport polls |
| `in_process_service.{hpp,cpp}` | the service on a thread named `uml-gnss`, and its endpoint |

`UML::GnssSyntheticSource` (`synthetic_source.{hpp,cpp}`) is a separate target
with the launcher's `--location` test sources: fixed, approximate, and a timed
route. Only the launcher and its unit test link it. `Endpoint` and
`makeInProcessService` take any `FixSource`.

## Wire contract

Version 1 has no feature bits and no configuration space, and two queues.

- Queue 0, receive: the driver posts empty buffers and the device fills them
  with the NMEA byte stream, a sentence or a part of one at a time.
- Queue 1, control: the driver sends `{le32 version = 1; le32 power}`. Power 1
  asks the host to start the receiver and 0 to stop it. A message of another
  size or version is ignored.

The receiver is powered from the first open of the node to the last close. The
host sends nothing while it is off, and a buffer that arrives at the driver
while the node is closed is dropped. A guest reset powers it off.

## The epoch

While the receiver is powered, the device writes one epoch each period (one
second) and at once when the host reports or clears a fix; a report restarts
the period. An epoch is six sentences of talker `GN`, each ended by CR LF, in
this order: `GGA`, `RMC`, `GSA`, `GST`, `VTG` and the proprietary `$PKRNF`. A
field the host does not know is empty, never zero. Coordinates are
`ddmm.mmmmmmm` and `dddmm.mmmmmmm` (1e-7 minute). A fix's sentences carry its
own UTC time while the fix is fresh (at most 10 seconds old) and that time
falls in a later hundredth of a second (the time's resolution) than the last
one written; a repeat of a held fix carries the epoch's time. Whatever the
clock does, the time of every epoch with a fix is at least one hundredth
beyond the one before: after a step back of the wall clock the times go on
from the last one written. With no fix the sentences carry the current UTC
time.

| | precise | approximate | no fix |
|---|---|---|---|
| GGA quality | 1 | 6 | 0 |
| RMC status / mode | `A` / `A` | `A` / `E` | `V` / `N` |
| GSA fix type | 3 with an altitude, else 2 | 2 | 1 |
| PKRNF class | `P` | `A` | `N` |

An approximate fix is the host's reduced-accuracy position (iOS): it is never a
satellite fix, and the stream says so. GGA carries the altitude above sea level
and the geoid separation (ellipsoidal altitude minus altitude). GST carries the
horizontal accuracy as a radial error divided by the square root of two on each
axis, and the vertical accuracy. The satellite count and the dilutions are
empty. `$PKRNF,<class>,<hacc>,<vacc>,<sacc>,<cacc>` carries what NMEA cannot:
the class, and the horizontal, vertical, speed and course accuracies (meters,
meters, meters per second, degrees) as the receiver reports them.

## Holding a fix

The host reports a fix when its source gives a new one, and a device that
stands still gives none for long stretches, so silence means "unchanged": the
receiver holds the newest fix and reports it every epoch (`heldFix` in
`fix.hpp`, and the epoch's time above), at the framework's pace, for as long
as the host's session is live. The host withdraws it with `Endpoint::clear()`
(the session stopped, the access went or was refused); a guest power-off
ends it too, at the endpoint itself and not when the host has heard of it, so
a reopened receiver is never given the session before's position. A report
made after the power-off is the next session's and is kept for its power-on. A host the system cannot place right now (Core Location's
"location unknown", which it says exactly when it has nothing new) withdraws
nothing.

- A fix is current for 20 minutes after it was measured, a precise one and an
  approximate one alike. Its age is by a monotonic clock that counts a sleep:
  the endpoint dates a measurement on it the first time it is given, from the
  fix's time and the host's clock then (a measurement in the future was made
  then), and keeps that instant. The same measurement offered again, such as a
  cached position after a clear, keeps its age, so neither a correction of the
  wall clock nor a second report makes a sample younger. A sample past its
  limit is retired until the host reports another measurement.
- A precise fix with a known speed of 1.5 m/s or more is a device that moves
  and may have lost its signal: it is current for 10 seconds only.
- Within 10 seconds of its time a fix is reported as measured. After that a
  precise fix's horizontal accuracy grows by 1.5 m for each further second
  (the most a walker could have drifted), so a stale position says so; an
  approximate fix is never widened, because the guest holds it to at least
  2000 m. A fix with no accuracy gains none.

After the bound the epoch reports no fix.

A withdrawal, an expiry and a power-off are decided where the bytes leave, at
each receive the guest makes, not when the device is told: the transport may
serve the guest's buffer first, and the guest may have taken only the front of
an epoch. What the guest has not taken of an epoch that carried a position is
never sent, and the epoch is judged by its own position's limit, not by a fix
that has replaced it since. If it has taken some, the next thing it is given is a `$PKRNF`
sentence of class `N`, which ends the epoch it holds with no fix (the guest's
parser ends an epoch there), and then an epoch of its own; a power-off with an
epoch half taken does the same at the next power-on. A guest that has taken
nothing more of an epoch for a whole period is woken, a half-taken epoch
included.

## Host side

```cpp
auto started = uml::gnss::makeInProcessService();
// started.service goes to the guest as virtio_uml.device=<name>:65534
started.endpoint->setPowerObserver([](bool on) { /* start or stop locating */ });
started.endpoint->report(fix);   // any thread
```

The power observer is called on the device's thread with true when the guest
powers its receiver and false when it stops or the guest resets, and it must
return quickly. `makeInProcessService` takes a `FixSource` that replaces the
host's reports; the launcher's `--location` builds one
(`fixed:LAT,LON[,ALT[,ACC]]`, `approximate:LAT,LON` or `route:PATH`, where a
route file holds `SECONDS,LAT,LON[,ALT[,ACC]]` lines and is played from the
guest's power-on). `fixed` dates its fix with every query, as a live receiver
does. Nothing here reads a real location. The test launcher
`uml-darwin-gnss-test`, which no product links or installs, adds
`silent:LAT,LON[,ALT[,ACC]]` (`test_source.hpp`): the `fixed:` fix reported
once, at the guest's power-on, and then held as above, as a host that stands
still is. The test launchers (this one and the Android
`uml-darwin-android17-gnss-test`) also take
`interrupted:LAT,LON,ALT,SPEED,COURSE[,GROUP]`: an approximate fix that carries
an altitude, a speed and a course, as iOS gives one, that the source takes back
once per power-on, between the two buffers of one epoch. The device asks its
source once to make an epoch and once for each buffer it serves, so the source
counts the queries of an epoch (a gap of 500 ms starts the next one) and
answers the third of epoch `GROUP` (4 by default, the first epoch is 0) with no
fix; it never reads the time to decide. It writes every query and power change
to stderr, one line each, which is the evidence that a run's cut landed. The
product launchers refuse both forms.

## Suspend

A guest suspend disables the device's rings, and a disabled ring is given no
data: the receive buffers wait and are filled after the resume with the newest
epoch. The control queue keeps its requests on a disabled ring, so a power
message sent just before the suspend is not lost. The guest driver is not a
wake source. A guest that suspended itself (Android once its display is off)
takes none of an epoch for a whole period, and the device then calls the
endpoint's wake hook once per period; the runtime sends the same wake as a
phone's power key (`uml_emulator_wake`). A guest the host quiesced stays
suspended until the host resumes it.

## Testing

`tests/unit/gnss` drives the device through its queues and its event descriptor
with synthetic fixes (`ctest -R '^(gnss|virtio-gnss)'`). `guest-gnss-receiver`
(`tests/integration/gnss`) checks the whole path on a Linux guest, including a
suspend the guest enters by itself with the receiver closed and open, and
`guest-gnss-holds-fix` (on the test launcher) that a host's one report
(`silent:`) is still reported, with the epoch's time and the widened accuracy,
more than a minute later. `gnss-hal-interrupted` (unit) reads the interrupted
source's cut through the real device and the guest HAL's parser and listener
policy; `android-gnss-listener` (integration, opt-in) does it on an Android
image.
