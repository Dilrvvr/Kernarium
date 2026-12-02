# Virtio GPU device

`VirtioGpuDevice` is the host end of the guest's Virtio-GPU device: the 2D
path, the Virgl renderer and the Venus render server, behind the common
vhost-user transport (`gpu_vhost_user_server.cpp`). [`docs/graphics.md`](../../../docs/graphics.md)
owns the rendering path and its limits; this file owns what the device does
for the request gate.

## While the request gate is held

The runtime closes the gate (`darwin/device/vhost_user/request_gate.hpp`) while
a guest keeps running with its screen off, and iOS lets no GPU work run. While
it is closed the device calls nothing of the renderer or the display. It
answers at once what needs none of them: the display, EDID and memory queries,
a capability set it has fetched, and a cursor command; and it answers as a
success, keeps in order and runs when the gate opens, the Virgl submissions
that only change state, create, draw or copy on the host, and the creation and
destruction of Virgl contexts, resources, their backing and their attachment,
a transfer to the host of a resource that has its backing (the bytes it reads
are copied when it arrives, to the spool's 4 MiB, and it runs on the copy,
unless a waiting readback or a waiting request that names the resource is ahead
of it, and then it waits too),
with a fence answered when the command is kept and not run. What needs the
host's GPU or its data waits, parked by the server in the order it came (no
more than a ring's size from each ring, and at most 4 MiB counting each
request, its chain and a fixed cost): transfers from the host
and any that would pass the spool, the commands that return host data, a
client's PIPE_RESOURCE_CREATE and the blob that names it, resource mapping, the
scanout, every Venus command, anything that reads or writes the
guest's pages when it runs (a buffer the renderer keeps in them: its creation,
backing and end, and an inline write), and a command that would pass the
spool's 4 MiB or 2,048 entries. The requests
behind a waiting one are answered all the same, and everything runs in the order
it came when the gate opens, except that a request with a fence waits behind a
waiting one that has one, because the guest retires its fences in order. A fence
the guest is owed when the gate closes is answered then, without the renderer,
so none is owed while it is closed; the job in flight may then give the guest
wrong readback or compute data through mapped memory, or lose a cached layer
that stays missing until it is redrawn, and host memory stays safe.
A ring the front end stops while it is closed ends the chains it parked and
nothing else, and the base the front end is given counts them as taken; the
device is not reset, so nothing reaches the renderer.
While it is closed the gate names the guest processes that own a request it
left waiting (`RequestGate::waiters`, read through the runtime's
`read_gpu_waiters`), for the application to freeze until it opens.
The device's own timers (the idle trim, the memory evaluation,
the fence poll) wait for the gate too, also while it discards for a guest that
is ending, which the device then answers without the renderer.

## Build and test

`gpu-device-held-gate`, `gpu-device-held-spool` and `gpu-device-held-waiters`
(`ctest -R gpu-device-held` in the `macos-unit-gpu` tree) hold the contract above.
