#!/usr/bin/env python3
"""Tiny YouTube "Link with TV code" remote, standard library only.

Prototype for the ESP32 smash button: proves the lounge API steps on the Mac
before they are ported to C.

  python3 tools/yt_remote.py pair 123456789012   # code from TV: Settings > Link with TV code
  python3 tools/yt_remote.py next                # skip to the next video
  python3 tools/yt_remote.py status              # print what the TV reports
  python3 tools/yt_remote.py serve [port]        # big NEXT button at http://127.0.0.1:8790
"""
import json
import os
import re
import socket
import sys
import threading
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


LOCKOUT = 5  # seconds: a press is ignored until the TV reports the new video or this passes


def skip(verbose=False, trace=False, timeout=LOCKOUT):
    """Send next and wait (until `timeout` s after the press) for the TV to report a different
    video. Returns (ok, before, after)."""
    t0 = time.perf_counter()

    def mark(what):
        if trace:
            print(f"  +{(time.perf_counter() - t0) * 1000:5.0f} ms  {what}", flush=True)

    state = load()
    refresh_token(state)
    mark("token refreshed")
    sess, body = bind(state)
    mark("session bound")
    if verbose:
        print("bound; events:", events(body))
    before = re.search(r'"playlistModified",\{[^}]*"videoId":"([^"]+)"', body)
    before = before.group(1) if before else None
    status, resp = command(state, sess, "next")
    mark(f"next sent (HTTP {status})")
    if verbose:
        print("next ->", status, resp[:200])
    for name, payload in watch(state, sess, max(0.5, timeout - (time.perf_counter() - t0))):
        vid = re.search(r'"videoId":"([^"]+)"', payload)
        st = re.search(r'"state":"(-?\d+)"', payload)
        if name != "noop":
            mark(name + (f" video={vid.group(1)}" if vid else "") + (f" state={st.group(1)}" if st else ""))
        if name == "nowPlaying" and vid and before is None:
            before = vid.group(1)  # first report replays the current video
        elif name == "nowPlaying" and vid and vid.group(1) != before:
            return True, before, vid.group(1)
    return False, before, None


PAGE = b"""<!DOCTYPE html><html><head><meta charset="utf-8"><title>Smash Button</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>
body{margin:0;height:100vh;display:flex;flex-direction:column;align-items:center;justify-content:center;
background:#111;color:#ddd;font:18px -apple-system,system-ui,sans-serif}
button{width:240px;height:240px;border-radius:50%;border:0;background:#d22;color:#fff;font-family:inherit;font-size:32px;font-weight:700;
box-shadow:0 12px 0 #811,0 16px 30px #000;cursor:pointer}
button:active{transform:translateY(10px);box-shadow:0 2px 0 #811,0 4px 10px #000}
button:disabled{background:#933;cursor:wait}
#msg{margin-top:40px;min-height:1.5em}
</style></head><body>
<button id="b">NEXT</button><div id="msg">Press to skip the video on the TV</div>
<script>
const b=document.getElementById("b"),msg=document.getElementById("msg");
b.onclick=async()=>{b.disabled=true;msg.textContent="Skipping...";
 try{const r=await (await fetch("/next",{method:"POST"})).json();
  msg.textContent=r.busy?"Still skipping - press ignored":r.ok?"Skipped \u2714":r.error?"Error: "+r.error:"TV didn\u2019t skip - press again";}
 catch(e){msg.textContent="Server not reachable";}
 b.disabled=false;};
</script></body></html>"""


def serve(port=8790):
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

    armed = threading.Lock()  # held while a skip is in flight; extra presses are dropped

    class Handler(BaseHTTPRequestHandler):
        def send(self, code, ctype, data):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            self.send(200, "text/html; charset=utf-8", PAGE)

        def do_POST(self):
            if self.path != "/next":
                return self.send(404, "text/plain", b"not found")
            if not armed.acquire(blocking=False):
                result = {"ok": False, "busy": True}
                print("press -> ignored (skip still in flight)", flush=True)
                return self.send(200, "application/json", json.dumps(result).encode())
            try:
                ok, before, after = skip(trace=True)
                result = {"ok": ok, "before": before, "after": after}
            except Exception as e:
                result = {"ok": False, "error": str(e)[:200]}
            finally:
                armed.release()
            print("press ->", result, flush=True)
            self.send(200, "application/json", json.dumps(result).encode())

    print(f"Smash button at http://127.0.0.1:{port}  (Ctrl-C to stop)", flush=True)
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()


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
        ok, before, after = skip(verbose=True)
        if ok:
            print(f"SKIPPED: {before} -> {after}")
        else:
            print(f"NOT SKIPPED: still on {before} after {LOCKOUT} s")
            sys.exit(1)
    elif what == "serve":
        serve(int(sys.argv[2]) if len(sys.argv) > 2 else 8790)
    else:
        print(__doc__)


if __name__ == "__main__":
    main()
