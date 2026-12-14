#!/usr/bin/env python3
"""Tiny YouTube "Link with TV code" remote, standard library only.

Prototype for the ESP32 smash button: proves the lounge API steps on the Mac
before they are ported to C.

  python3 tools/yt_remote.py pair 123456789012   # code from TV: Settings > Link with TV code
  python3 tools/yt_remote.py next                # skip to the next video
  python3 tools/yt_remote.py status              # print what the TV reports
"""
import json
import os
import re
import socket
import sys
import time
import urllib.parse
import urllib.request
import uuid

API = "https://www.youtube.com/api/lounge"
STATE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pairing.json")
REMOTE_NAME = "Smash Button"


def post(url, fields):
    data = urllib.parse.urlencode(fields).encode()
    req = urllib.request.Request(
        url, data=data, headers={"Content-Type": "application/x-www-form-urlencoded"}
    )
    with urllib.request.urlopen(req, timeout=15) as r:
        return r.status, r.read().decode("utf-8", "replace")


def load():
    with open(STATE) as f:
        return json.load(f)


def save(state):
    with open(STATE, "w") as f:
        json.dump(state, f, indent=2)


def pair(code):
    code = code.replace(" ", "").replace("-", "")
    _, body = post(f"{API}/pairing/get_screen", {"pairing_code": code})
    screen = json.loads(body)["screen"]
    state = {
        "screen_id": screen["screenId"],
        "lounge_token": screen["loungeToken"],
        "screen_name": screen.get("name", ""),
        "remote_id": str(uuid.uuid4()),
    }
    save(state)
    print(f"Paired with '{state['screen_name']}' (screenId {state['screen_id'][:8]}...)")


def refresh_token(state):
    _, body = post(f"{API}/pairing/get_lounge_token_batch", {"screen_ids": state["screen_id"]})
    state["lounge_token"] = json.loads(body)["screens"][0]["loungeToken"]
    save(state)


def bind(state):
    url = f"{API}/bc/bind?" + urllib.parse.urlencode(
        {"RID": 1, "VER": 8, "CVER": 1, "auth_failure_option": "send_error"}
    )
    _, body = post(url, {
        "app": "web",
        "mdx-version": "3",
        "name": REMOTE_NAME,
        "id": state["remote_id"],
        "device": "REMOTE_CONTROL",
        "capabilities": "que,dsdtr,atp",
        "magnaKey": "cloudPairedDevice",
        "ui": "false",
        "theme": "cl",
        "loungeIdToken": state["lounge_token"],
    })
    sid = re.search(r'\["c","([^"]+)"', body)
    gsid = re.search(r'\["S","([^"]+)"', body)
    if not sid or not gsid:
        raise RuntimeError("bind failed: " + body[:300])
    aid = max((int(n) for n in re.findall(r"\[(\d+),\[\"", body)), default=0)
    return {"sid": sid.group(1), "gsid": gsid.group(1), "aid": aid, "rid": 2, "ofs": 0}, body


def command(state, sess, cmd, **params):
    url = f"{API}/bc/bind?" + urllib.parse.urlencode({
        "SID": sess["sid"], "gsessionid": sess["gsid"], "RID": sess["rid"],
        "VER": 8, "CVER": 1, "AID": sess["aid"], "loungeIdToken": state["lounge_token"],
    })
    fields = {"count": 1, "ofs": sess["ofs"], "req0__sc": cmd}
    fields.update({f"req0_{k}": v for k, v in params.items()})
    sess["rid"] += 1
    sess["ofs"] += 1
    return post(url, fields)


def watch(state, sess, seconds):
    """Long-poll the session and yield (event, payload) pairs for up to `seconds`."""
    url = f"{API}/bc/bind?" + urllib.parse.urlencode({
        "SID": sess["sid"], "gsessionid": sess["gsid"], "RID": "rpc", "VER": 8, "CVER": 1,
        "AID": sess["aid"], "loungeIdToken": state["lounge_token"], "TYPE": "xmlhttp", "CI": 0,
    })
    end = time.time() + seconds
    try:
        with urllib.request.urlopen(url, timeout=seconds) as r:
            while time.time() < end:
                chunk = r.read1(4096).decode("utf-8", "replace")
                if not chunk:
                    return
                for m in re.finditer(r'\["(\w+)",?(\{.*?\})?\]\]', chunk, re.S):
                    yield m.group(1), m.group(2) or ""
    except (socket.timeout, TimeoutError):
        return


def connect():
    state = load()
    refresh_token(state)
    sess, body = bind(state)
    return state, sess, body


def events(body):
    names = re.findall(r'\[\d+,\["([A-Za-z]+)"', body)
    return ", ".join(names)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return
    what = sys.argv[1]
    if what == "pair":
        pair(sys.argv[2])
    elif what == "status":
        _, _, body = connect()
        print("events:", events(body))
        for m in re.finditer(r'\["(nowPlaying|onStateChange|loungeStatus)",(\{.*?\})\]', body):
            print(m.group(1), m.group(2)[:400])
    elif what == "next":
        state, sess, body = connect()
        print("bound; events:", events(body))
        before = re.search(r'"playlistModified",\{[^}]*"videoId":"([^"]+)"', body)
        before = before.group(1) if before else None
        status, resp = command(state, sess, "next")
        print("next ->", status, resp[:200])
        for name, payload in watch(state, sess, 10):
            vid = re.search(r'"videoId":"([^"]+)"', payload)
            if name == "nowPlaying" and vid and before is None:
                before = vid.group(1)  # first report replays the current video
            elif name == "nowPlaying" and vid and vid.group(1) != before:
                print(f"SKIPPED: {before} -> {vid.group(1)}")
                return
        print(f"NOT SKIPPED: still on {before} after 10 s")
        sys.exit(1)
    else:
        print(__doc__)


if __name__ == "__main__":
    main()
