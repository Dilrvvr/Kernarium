#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Guest side of guest-virtio-sound-two-streams: PCM device 0 has two playback
substreams and a capture one, and the two playback substreams play at once.

The Virtio sound device advertises a second playback stream after the capture
stream, which the guest driver gives PCM device 0 as playback substream 1. The
probe checks that a second open of the device takes the free substream and a
third one is refused; that each substream has its own parameters; that both
play at once, each at the rate real time asks of it with the null audio output
(the frames written, less what the ring holds, are the time passed), each
reporting no latency past a completion; that one substream stopping, closing
and opening again does not touch the other; and that the capture stream is
still PCM device 0's capture substream.

Prints "VSND two-streams ok" or "VSND two-streams FAIL: <reason>" with what it
measured; the exit status is the number of failures.
"""

import ctypes
import re
import sys
import threading
import time

RATE = 48000
CHANNELS = 2
FRAME = 4
FORMAT_S16_LE = 2
ACCESS_RW_INTERLEAVED = 3
PLAYBACK = 0
CAPTURE = 1
EBUSY = 16
# A blocking open waits for a free substream; a non-blocking one is refused.
SND_PCM_NONBLOCK = 1
# The first stream's periods are 20 ms and the second's 40 ms, in four of
# them: a buffer of each size, which the device must keep apart.
FIRST_LATENCY_US = 80000
SECOND_LATENCY_US = 160000
PLAY_SECONDS = 2.0
WARMUP_SECONDS = 0.5
# What real time asks of a stream that writes as fast as it may: the frames
# written less the ring's worth, over the time, within this much of the rate.
RATE_TOLERANCE = 0.12
PCM = "/proc/asound/card0/pcm0%s"

alsa = ctypes.CDLL("libasound.so.2")
alsa.snd_pcm_open.argtypes = [
    ctypes.POINTER(ctypes.c_void_p),
    ctypes.c_char_p,
    ctypes.c_int,
    ctypes.c_int,
]
alsa.snd_pcm_set_params.argtypes = [
    ctypes.c_void_p,
    ctypes.c_int,
    ctypes.c_int,
    ctypes.c_uint,
    ctypes.c_uint,
    ctypes.c_int,
    ctypes.c_uint,
]
alsa.snd_pcm_writei.restype = ctypes.c_long
alsa.snd_pcm_writei.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
alsa.snd_pcm_delay.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_long)]
alsa.snd_pcm_status_sizeof.restype = ctypes.c_size_t
alsa.snd_pcm_status.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
alsa.snd_pcm_status_get_delay.restype = ctypes.c_long
alsa.snd_pcm_status_get_delay.argtypes = [ctypes.c_void_p]
alsa.snd_pcm_status_get_avail.restype = ctypes.c_ulong
alsa.snd_pcm_status_get_avail.argtypes = [ctypes.c_void_p]
alsa.snd_strerror.restype = ctypes.c_char_p
alsa.snd_strerror.argtypes = [ctypes.c_int]
for name in ("snd_pcm_drain", "snd_pcm_close", "snd_pcm_start"):
    getattr(alsa, name).argtypes = [ctypes.c_void_p]

PARAMETER = re.compile(r"(period_size|buffer_size): (\d+)")


class Failure(Exception):
    """An assertion failed; the message says what was measured."""


def describe(code):
    return f"{code} ({alsa.snd_strerror(int(code)).decode()})"


def read(path):
    with open(path) as handle:
        return handle.read()


def substream(direction, number):
    """The (period_size, buffer_size) frames of a configured substream, or
    None while it is closed or has no parameters."""
    suffix = "p" if direction == PLAYBACK else "c"
    text = read(f"{PCM % suffix}/sub{number}/hw_params")
    sizes = dict((key, int(value)) for key, value in PARAMETER.findall(text))
    if "period_size" not in sizes:
        return None
    return sizes["period_size"], sizes["buffer_size"]


def state(direction, number):
    suffix = "p" if direction == PLAYBACK else "c"
    match = re.search(r"state: (\w+)", read(f"{PCM % suffix}/sub{number}/status"))
    return match.group(1) if match else "closed"


class Stream:
    def __init__(self, direction, latency_us):
        self.direction = direction
        self.pcm = ctypes.c_void_p()
        code = alsa.snd_pcm_open(ctypes.byref(self.pcm), b"hw:0,0", direction, 0)
        if code < 0:
            raise Failure(f"the open returned {describe(code)}")
        self.open = True
        code = alsa.snd_pcm_set_params(
            self.pcm,
            FORMAT_S16_LE,
            ACCESS_RW_INTERLEAVED,
            CHANNELS,
            RATE,
            0,
            latency_us,
        )
        if code < 0:
            self.close()
            raise Failure(f"snd_pcm_set_params returned {describe(code)}")
        self.status = ctypes.create_string_buffer(alsa.snd_pcm_status_sizeof())
        self.frames = 0

    def close(self):
        if self.open:
            self.open = False
            alsa.snd_pcm_close(self.pcm)

    def configure(self, period, buffer_frames):
        self.period = period
        self.buffer = buffer_frames
        self.data = ctypes.create_string_buffer(period * FRAME)

    def write(self):
        written = alsa.snd_pcm_writei(self.pcm, self.data, self.period)
        if written < 0:
            raise Failure(f"a write returned {describe(written)}")
        if written != self.period:
            raise Failure(f"a write took {written} of {self.period} frames")
        self.frames += written

    def latency_past_completion(self):
        """The delay less the frames queued, in frames."""
        code = alsa.snd_pcm_status(self.pcm, self.status)
        if code < 0:
            raise Failure(f"snd_pcm_status returned {describe(code)}")
        queued = self.buffer - alsa.snd_pcm_status_get_avail(self.status)
        return alsa.snd_pcm_status_get_delay(self.status) - queued


class Player(threading.Thread):
    """Writes a stream with blocking writes until told to stop."""

    def __init__(self, stream):
        super().__init__(daemon=True)
        self.stream = stream
        self.stopped = threading.Event()
        self.failure = None
        self.latencies = set()

    def run(self):
        # The first completions come before the device has reported any
        # latency, and a stream that has not started reports no delay.
        collect_from = time.monotonic() + WARMUP_SECONDS
        try:
            while not self.stopped.is_set():
                self.stream.write()
                if time.monotonic() >= collect_from:
                    self.latencies.add(self.stream.latency_past_completion())
        except Failure as failure:
            self.failure = failure

    def finish(self):
        self.stopped.set()
        self.join(5.0)
        if self.is_alive():
            raise Failure("a stream's writer did not end")
        if self.failure is not None:
            raise self.failure


def open_playback(latency_us):
    return Stream(PLAYBACK, latency_us)


def check_rate(name, stream, frames_before, frames_after, seconds):
    """The stream took the frames that real time asks of it: what it wrote,
    less the ring's worth, over the time."""
    played = frames_after - frames_before
    rate = played / seconds
    print(
        f"VSND two-streams {name}: {played} frames in {seconds:.2f} s = "
        f"{rate:.0f} Hz (buffer {stream.buffer}, period {stream.period})",
        flush=True,
    )
    if abs(rate - RATE) > RATE * RATE_TOLERANCE:
        raise Failure(
            f"{name} played at {rate:.0f} Hz, not {RATE} Hz: the "
            "stream is not paced at its own rate"
        )


def measure():
    # The device: two playback substreams and one capture substream.
    info = read(PCM % "p/info")
    if not re.search(r"subdevices_count\s*:\s*2\b", info):
        raise Failure(f"PCM device 0 has not two playback substreams:\n{info}")
    if not re.search(r"subdevices_count\s*:\s*1\b", read(PCM % "c/info")):
        raise Failure("PCM device 0 has not one capture substream")

    first = open_playback(FIRST_LATENCY_US)
    second = None
    capture = None
    players = []
    try:
        sizes = substream(PLAYBACK, 0)
        if sizes is None or substream(PLAYBACK, 1) is not None:
            raise Failure("the first open did not take playback substream 0")
        first.configure(*sizes)

        # The second open takes the free substream, with parameters of its own.
        second = open_playback(SECOND_LATENCY_US)
        sizes_second = substream(PLAYBACK, 1)
        if sizes_second is None:
            raise Failure("the second open did not take playback substream 1")
        second.configure(*sizes_second)
        if substream(PLAYBACK, 0) != (first.period, first.buffer):
            raise Failure("the second open changed the first substream")
        if sizes_second == sizes:
            raise Failure("the substreams were not given parameters of their own")
        print(
            f"VSND two-streams first period {first.period} buffer "
            f"{first.buffer}; second period {second.period} buffer "
            f"{second.buffer}",
            flush=True,
        )

        # A third open finds none free.
        extra = ctypes.c_void_p()
        code = alsa.snd_pcm_open(ctypes.byref(extra), b"hw:0,0", PLAYBACK, SND_PCM_NONBLOCK)
        if code != -EBUSY:
            if code >= 0:
                alsa.snd_pcm_close(extra)
            raise Failure(f"a third open returned {describe(code)}, not EBUSY")

        # Capture is the device's own, and still takes its own stream beside
        # them: it negotiates its parameters.
        capture = Stream(CAPTURE, 80000)
        sizes_capture = substream(CAPTURE, 0)
        if sizes_capture is None:
            raise Failure("the capture open did not take capture substream 0")
        capture.configure(*sizes_capture)

        # Both play at once, each at its own rate.
        players = [Player(first), Player(second)]
        for player in players:
            player.start()
        time.sleep(1.0)
        for index, name in enumerate(("first", "second")):
            if state(PLAYBACK, index) != "RUNNING":
                raise Failure(
                    f"the {name} substream is {state(PLAYBACK, index)}"
                    ", not RUNNING, while both play"
                )
        before = [first.frames, second.frames]
        started = time.monotonic()
        time.sleep(PLAY_SECONDS)
        seconds = time.monotonic() - started
        after = [first.frames, second.frames]
        check_rate("first", first, before[0], after[0], seconds)
        check_rate("second", second, before[1], after[1], seconds)

        # One substream ends and opens again; the other plays on.
        players[0].finish()
        if players[0].latencies != {0}:
            raise Failure(
                "the first substream reported a latency past a "
                f"completion of {sorted(players[0].latencies)} frames"
            )
        alsa.snd_pcm_drain(first.pcm)
        first.close()
        if substream(PLAYBACK, 0) is not None:
            raise Failure("the first substream stayed configured after its close")
        mark = second.frames
        time.sleep(0.5)
        if second.frames - mark < RATE * 0.5 * (1 - RATE_TOLERANCE) - second.buffer:
            raise Failure("the second substream stopped while the first closed")
        if state(PLAYBACK, 1) != "RUNNING":
            raise Failure("the second substream did not keep running")

        first = open_playback(FIRST_LATENCY_US)
        sizes = substream(PLAYBACK, 0)
        if sizes is None:
            raise Failure("the reopened device did not take substream 0")
        first.configure(*sizes)
        players[0] = Player(first)
        players[0].start()
        time.sleep(1.0)
        before = [first.frames, second.frames]
        started = time.monotonic()
        time.sleep(1.0)
        seconds = time.monotonic() - started
        check_rate("first again", first, before[0], first.frames, seconds)
        check_rate("second beside it", second, before[1], second.frames, seconds)
        for player in players:
            player.finish()
        if players[1].latencies != {0}:
            raise Failure(
                "the second substream reported a latency past a "
                f"completion of {sorted(players[1].latencies)} frames"
            )
    finally:
        for player in players:
            player.stopped.set()
        for stream in (first, second, capture):
            if stream is not None:
                stream.close()


def main():
    try:
        measure()
    except Failure as failure:
        print(f"VSND two-streams FAIL: {failure}", flush=True)
        return 1
    print("VSND two-streams ok", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
