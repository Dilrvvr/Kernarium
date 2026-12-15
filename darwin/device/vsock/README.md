# Virtio vsock

`UML::VsockDevice` is the host end of the guest's virtio-vsock device (Virtio
device 19) over the common vhost-user transport. It carries byte streams
between a host application and guest services (such as `adbd` on port 5555 for
Andarium) with no listening host socket and no network between them.

The host only opens connections. The guest is CID 3 and the host CID 2, and the
device offers stream sockets alone with no optional feature.

## Rules the device keeps

- **Stream data on a disabled ring stays.** Transmit buffers stay on a ring
  disabled for suspend and run after resume (`keepsRequestsOnDisabledRing()`).
- **A request is never deferred.** `processQueue` returns `complete` or
  `retry`, because disabling a ring with a deferred request pending resets the
  device and ends every connection. Connections therefore survive guest
  autosuspend and host quiesce. The event queue always retries.
- **Every guest-initiated request is answered with an RST**, as is a packet for
  another CID, socket type, or unknown connection.
- **Device index stability.** The device is appended after earlier Virtio
  devices so existing device indices do not shift (Android vendor policy names
  the battery's sysfs path by position).

## Connections

Flow control follows Virtio 1.2 section 5.10.6.3, with a bounded number of
concurrent connections (`Gateway::maximumConnections`). A device reset, guest
restart or service stop closes every host end (EOF to the application) and
fails opens in flight with `ECONNRESET`.
If a write to the host fails because the peer closed, the device delivers
readable host data under the guest's receive credit before sending the reset.
It discards further guest writes during this drain and resets the stream
at 250 ms, or sooner if the guest writes without room to receive.

```cpp
uml::vsock::InProcessService started = uml::vsock::makeInProcessService();
// started.service goes to the guest as virtio_uml.device=<name>:19
int fd = started.endpoint->connect(5555, std::chrono::seconds(5));
```

`Endpoint` (`endpoint.hpp`) provides blocking and non-blocking open/attach APIs
and outlives the device, answering `-ENODEV` once stopped. Wait for the
application's end with `poll` or a kqueue before reading it: the device reports
a guest half-close as `shutdown(SHUT_WR)`, governed by the
[local stream socket rule](../../../docs/architecture.md#local-stream-sockets).

## The forwarder

macOS launchers take repeatable `--vsock-forward=[127.0.0.1:]HOSTPORT-GUESTPORT`
(loopback only), adding the device only when given and keeping listeners bound
across in-process guest restarts.

## Tests

`tests/unit/vsock` (unit) and `guest-vsock-stream` (integration, including
suspend/resume and guest restart).
