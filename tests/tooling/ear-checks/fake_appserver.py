#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for `codex app-server` that speaks the part of its protocol the judge uses.

usage: fake_appserver.py MODE

It answers the turn with a JSON object whose `notes` say what the client handed
it (the clip's file name and size, the files beside it, whether the question
mentions any word of an expectation, the environment names that look like
credentials), so a test can check the hand-over from the outside.
"""

import json
import os
import sys
import time

mode = sys.argv[1] if len(sys.argv) > 1 else "ok"
state = {"cwd": "", "input": []}


def send(message: dict) -> None:
    sys.stdout.write(json.dumps(message) + "\n")
    sys.stdout.flush()


def read() -> dict | None:
    line = sys.stdin.readline()
    return json.loads(line) if line.strip() else None


def answer(notes: str) -> str:
    return json.dumps(
        {
            "has_speech": True,
            "utterances": [
                {
                    "start_s": 0.1,
                    "end_s": 0.5,
                    "language": "en",
                    "speaker_id": "S1",
                    "verbatim_transcript": "hello",
                    "intelligibility": "clear",
                }
            ],
            "overlaps": [],
            "overlap_count": 0,
            "notes": notes,
        }
    )


def describe() -> str:
    audio = [item for item in state["input"] if item.get("type") == "localAudio"]
    text = " ".join(item.get("text", "") for item in state["input"] if item.get("type") == "text")
    path = audio[0]["path"] if audio else ""
    secrets = sorted(name for name in os.environ if "KEY" in name or "TOKEN" in name)
    return json.dumps(
        {
            "audio_items": len(audio),
            "clip_name": os.path.basename(path),
            "clip_bytes": os.path.getsize(path) if path and os.path.exists(path) else -1,
            "cwd_is_clip_dir": os.path.realpath(state["cwd"]) == os.path.dirname(path),
            "cwd_files": sorted(os.listdir(state["cwd"])),
            "secret_names": secrets,
            "prompt_mentions_expectation": "TalkBack" in text or "英语" in text,
        }
    )


def finish(turn: str, thread: str, text: str, status: str = "completed", error=None) -> None:
    item = {"type": "agentMessage", "id": "m1", "text": text}
    send({"method": "item/completed", "params": {"threadId": thread, "item": item}})
    send(
        {
            "method": "turn/completed",
            "params": {
                "threadId": thread,
                "turn": {"id": turn, "status": status, "error": error, "items": [item]},
            },
        }
    )


while True:
    message = read()
    if message is None:
        break
    method, ident = message.get("method"), message.get("id")
    params = message.get("params") or {}
    if method == "initialize":
        if mode == "crash":
            sys.exit(3)
        send({"id": ident, "result": {"userAgent": "fake"}})
    elif method == "initialized":
        continue
    elif method == "thread/start":
        state["cwd"] = params["cwd"]
        send({"id": ident, "result": {"thread": {"id": "t1"}}})
    elif method == "turn/start":
        state["input"] = params["input"]
        send({"id": ident, "result": {"turn": {"id": "u1", "status": "inProgress"}}})
        if mode == "silent":
            time.sleep(30)
        elif mode == "failed":
            finish("u1", "t1", "", "failed", {"message": "model refused"})
        elif mode == "bad-json":
            finish("u1", "t1", "I could not hear a clip.")
        elif mode == "fence":
            finish("u1", "t1", "```json\n" + answer(describe()) + "\n```")
        elif mode == "tool":
            send({"method": "item/completed", "params": {"item": {"type": "commandExecution"}}})
            finish("u1", "t1", answer(describe()))
        elif mode == "approval":
            send({"id": 900, "method": "item/commandExecution/requestApproval", "params": {}})
            reply = read() or {}
            ok = reply.get("id") == 900 and "error" in reply
            finish("u1", "t1", answer("approval refused" if ok else "approval ANSWERED"))
        else:
            finish("u1", "t1", answer(describe()))
