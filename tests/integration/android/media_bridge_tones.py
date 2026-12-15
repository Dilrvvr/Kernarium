# SPDX-License-Identifier: GPL-2.0-or-later
"""The audio files that the media bridge runner has the image's music player play, made without any codec.

The runner needs a track whose tags it knows (title, artist, album, a picture) and that the player can decode and
play for a minute. An MP3 file is an ID3v2.4 tag (UTF-8 text frames and an attached PNG picture) followed by MPEG-1
Layer III frames; a frame that is the 4-byte header and zeros has no main data, so it decodes to silence. The frame
header is mono, 44.1 kHz, 128 kbit/s, no padding: 417 bytes and 1152 samples a frame. The picture is one colour, so
that whatever scaling a player does to it, the runner can tell it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import dataclasses
import struct
import zlib

FRAME_HEADER = bytes((0xFF, 0xFB, 0x90, 0xC0))
FRAME_BYTES = 417
FRAME_SAMPLES = 1152
SAMPLE_RATE = 44100
PICTURE_SIDE = 96


@dataclasses.dataclass(frozen=True)
class Tone:
    title: str
    artist: str
    album: str
    color: tuple[int, int, int]
    file_name: str


TONES = (
    Tone(
        "Probe Tone One",
        "Probe Artist",
        "Probe Album",
        (200, 48, 48),
        "kernarium-media-probe-1.mp3",
    ),
    Tone(
        "Probe Tone Two",
        "Probe Artist",
        "Probe Album",
        (48, 160, 72),
        "kernarium-media-probe-2.mp3",
    ),
    Tone(
        "Tone, Three", "Probe Artist", "Probe Album", (56, 88, 208), "kernarium-media-probe-3.mp3"
    ),
)


def synchsafe(value: int) -> bytes:
    if not 0 <= value < 1 << 28:
        raise ValueError(value)
    return bytes(((value >> 21) & 0x7F, (value >> 14) & 0x7F, (value >> 7) & 0x7F, value & 0x7F))


def id3_frame(frame_id: str, data: bytes) -> bytes:
    return frame_id.encode("ascii") + synchsafe(len(data)) + b"\0\0" + data


def id3_text(frame_id: str, text: str) -> bytes:
    """A text frame in UTF-8 (encoding byte 3, which ID3v2.4 has)."""
    return id3_frame(frame_id, b"\x03" + text.encode("utf-8"))


def id3_picture(png_bytes: bytes) -> bytes:
    """An attached picture: ISO-8859-1 text, the MIME type, picture type 3 (front cover), no description."""
    return id3_frame("APIC", b"\x00" + b"image/png\0" + b"\x03" + b"\0" + png_bytes)


def id3_tag(frames: list[bytes]) -> bytes:
    body = b"".join(frames)
    return b"ID3\x04\x00\x00" + synchsafe(len(body)) + body


def chunk(kind: bytes, data: bytes) -> bytes:
    return (
        struct.pack(">I", len(data))
        + kind
        + data
        + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    )


def png(color: tuple[int, int, int], side: int = PICTURE_SIDE) -> bytes:
    """A square PNG of one colour (8-bit RGB, no interlace)."""
    row = b"\0" + bytes(color) * side
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(row * side, 9))
        + chunk(b"IEND", b"")
    )


def frame_count(seconds: float) -> int:
    return -(-int(seconds * SAMPLE_RATE) // FRAME_SAMPLES)


def mp3(tone: Tone, seconds: float = 60.0) -> bytes:
    tag = id3_tag(
        [
            id3_text("TIT2", tone.title),
            id3_text("TPE1", tone.artist),
            id3_text("TALB", tone.album),
            id3_picture(png(tone.color)),
        ]
    )
    frame = FRAME_HEADER + bytes(FRAME_BYTES - len(FRAME_HEADER))
    return tag + frame * frame_count(seconds)


def audio_seconds(data: bytes) -> float:
    """The playing time of a file made by `mp3`: what its frames hold after the tag."""
    if data[:3] != b"ID3":
        raise ValueError("no ID3 tag")
    size = 10 + sum((byte & 0x7F) << shift for byte, shift in zip(data[6:10], (21, 14, 7, 0)))
    return (len(data) - size) // FRAME_BYTES * FRAME_SAMPLES / SAMPLE_RATE
