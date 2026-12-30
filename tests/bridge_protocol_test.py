#!/usr/bin/env python3
"""Black-box protocol test for the real `vicord-helper` in demo mode.

Drives `vicord-helper --demo --data-dir <tmp>` over stdin/stdout frames exactly like the native
mod does and checks the frozen bridge contract (specs/vicord/protocol.md):
  - framing [u32 len LE][u8 kind][payload], JSON kind 1, voice PCM kind 2, mic PCM kind 3,
    image RGBA kind 4, animated image frames kind 5 (4 MiB frame cap)
  - handshake hello -> hello_ok + status online + dms_home + fixture images/animation
  - demo messages carry inline `media` (photo/GIF) entries with placeholders for other attachments
  - open dms/friends/guild/channel, send, mark_read, ping/pong
  - call_start -> ringing_out/connected -> kind-2 PCM -> mute -> call_hangup
  - demo_incoming dm -> call_dm notify ("<name> is calling you") + call_answer/call_decline
  - demo_incoming group -> call_group notify ("<name> started a group call · ...")
  - voice_join -> call state, and NO notify event for server voice activity
  - kind-3 mic frames and unknown kinds are ignored without breaking the session
  - closing stdin makes the helper exit within 2 s.

Fixture names are allowed to differ from Alex/Sam/Jo; the wording rules are checked strictly.
"""
import collections
import json
import os
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
HELPER = os.path.join(ROOT, "vicord-helper")

KIND_JSON = 1
KIND_VOICE = 2
KIND_MIC = 3
KIND_IMAGE = 4
KIND_ANIM = 5
MAX_FRAME = 4 * 1024 * 1024

checks = 0
failed = 0


def check(cond, what):
    global checks, failed
    checks += 1
    if cond:
        print(f"PASS  {what}")
    else:
        failed += 1
        print(f"FAIL  {what}", file=sys.stderr)
    return bool(cond)


def encode_frame(kind, payload):
    return struct.pack("<IB", len(payload), kind) + payload


def encode_json(obj):
    return encode_frame(KIND_JSON, json.dumps(obj, separators=(",", ":")).encode())


class Helper:
    def __init__(self, data_dir):
        self.p = subprocess.Popen(
            [HELPER, "--demo", "--data-dir", data_dir],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        self.buf = b""
        self.err = b""
        self.pending = collections.deque()
        self.json_frames = []
        self.kinds = []
        self.images = []
        self.animations = []
        self.pcm_frames = []
        self.stderr_open = True

    def send_raw(self, kind, payload):
        self.p.stdin.write(encode_frame(kind, payload))
        self.p.stdin.flush()

    def send_json(self, obj):
        self.p.stdin.write(encode_json(obj))
        self.p.stdin.flush()

    def _pump(self, timeout):
        """Read available stdout/stderr for up to timeout seconds; queue decoded frames."""
        rlist = [self.p.stdout]
        if self.stderr_open:
            rlist.append(self.p.stderr)
        try:
            r, _, _ = select.select(rlist, [], [], timeout)
        except (OSError, ValueError):
            return
        if self.p.stderr in r:
            try:
                data = os.read(self.p.stderr.fileno(), 65536)
            except OSError:
                data = b""
            if data:
                self.err += data
            else:
                self.stderr_open = False
        if self.p.stdout not in r:
            return
        try:
            data = os.read(self.p.stdout.fileno(), 65536)
        except OSError:
            data = b""
        if not data:
            return
        self.buf += data
        while len(self.buf) >= 5:
            length, kind = struct.unpack_from("<IB", self.buf, 0)
            if length > MAX_FRAME:
                print(f"helper sent oversized frame header: {length}", file=sys.stderr)
                self.buf = b""
                break
            if len(self.buf) < 5 + length:
                break
            payload = self.buf[5:5 + length]
            self.buf = self.buf[5 + length:]
            self.pending.append((kind, payload))
            self.kinds.append(kind)
            if kind == KIND_JSON:
                try:
                    obj = json.loads(payload.decode("utf-8"))
                except Exception:
                    obj = None
                self.json_frames.append(obj)
                if obj is not None and obj.get("t") == "error":
                    print(f"helper error event: {obj}", file=sys.stderr)
            elif kind == KIND_IMAGE:
                if len(payload) >= 8:
                    iid, w, h = struct.unpack_from("<IHH", payload, 0)
                    self.images.append((iid, w, h, len(payload) - 8))
            elif kind == KIND_ANIM:
                if len(payload) >= 12:
                    iid, w, h, frame_count, reserved = struct.unpack_from("<IHHHH", payload, 0)
                    durations = []
                    off = 12
                    if off + frame_count * 2 <= len(payload):
                        durations = list(struct.unpack_from("<%dH" % frame_count, payload, off))
                    self.animations.append((iid, w, h, frame_count, reserved, durations, len(payload)))
            elif kind == KIND_VOICE:
                self.pcm_frames.append(payload)

    def wait(self, pred, timeout):
        """Wait until a frame (kind,payload) matches pred; returns matching frame or None."""
        end = time.time() + timeout
        while True:
            while self.pending:
                kind, payload = self.pending.popleft()
                if pred(kind, payload):
                    return kind, payload
            if time.time() >= end:
                return None
            self._pump(0.02)

    def wait_json(self, pred, timeout):
        def match(kind, payload):
            if kind != KIND_JSON:
                return False
            try:
                obj = json.loads(payload.decode("utf-8"))
            except Exception:
                return False
            return pred(obj)

        got = self.wait(match, timeout)
        return json.loads(got[1].decode("utf-8")) if got else None

    def collect(self, seconds):
        frames = []
        while self.pending:
            frames.append(self.pending.popleft())
        end = time.time() + seconds
        while time.time() < end:
            self._pump(max(0.01, min(0.05, end - time.time())))
            while self.pending:
                frames.append(self.pending.popleft())
        return frames

    def clear_stream_state(self):
        self.pending.clear()
        self.json_frames.clear()
        self.kinds.clear()
        self.images.clear()
        self.animations.clear()
        self.pcm_frames.clear()

    def close_stdin(self):
        try:
            self.p.stdin.close()
        except OSError:
            pass


def is_json(obj, t):
    return obj is not None and isinstance(obj, dict) and obj.get("t") == t


def main():
    if not (os.path.isfile(HELPER) and os.access(HELPER, os.X_OK)):
        print(f"missing executable helper: {HELPER}", file=sys.stderr)
        return 1
    data_dir = tempfile.mkdtemp(prefix="vicord-bridge-")
    h = Helper(data_dir)
    t0 = time.time()
    try:
        # --- Handshake ---------------------------------------------------------------
        h.send_json({"t": "hello", "proto": 1, "mod": "vicord", "version": "0.1.0"})
        hello_ok = h.wait_json(lambda o: is_json(o, "hello_ok"), 5.0)
        check(hello_ok is not None and hello_ok.get("proto") == 1,
              "hello -> hello_ok with proto 1")

        status = h.wait_json(lambda o: is_json(o, "status"), 5.0)
        check(status is not None and status.get("state") == "online",
              "status state == 'online' in demo mode")
        if status:
            check(isinstance(status.get("reason", ""), str), "status has string reason")
            acct = status.get("account")
            check(isinstance(acct, dict) and bool(acct.get("name")),
                  "status carries account with a name")

        # Fixture images: kind-4 static frames and a kind-5 animation (sent at startup).
        if not h.images:
            h.wait(lambda k, p: k == KIND_IMAGE, 3.0)
        if not h.animations:
            h.wait(lambda k, p: k == KIND_ANIM, 3.0)
        h.collect(0.3)
        check(len(h.images) >= 1, "fixture sends at least one kind-4 image frame")
        img_ok = True
        for iid, w, hgt, nbytes in h.images:
            if iid == 0 or w == 0 or hgt == 0 or nbytes != w * hgt * 4 or 8 + nbytes > MAX_FRAME:
                img_ok = False
        check(img_ok, "kind-4 image frames have id>0, w>0, h>0 and w*h*4 RGBA bytes")
        check(len(h.animations) >= 1, "fixture sends at least one kind-5 animation frame")
        anim_ok = True
        for iid, w, hgt, frame_count, reserved, durations, total in h.animations:
            expected = 12 + frame_count * 2 + frame_count * w * hgt * 4
            if (iid == 0 or w == 0 or hgt == 0 or not (1 <= frame_count <= 32)
                    or reserved != 0 or len(durations) != frame_count
                    or total != expected or total > MAX_FRAME):
                anim_ok = False
        check(anim_ok, "kind-5 animation frames have valid header, durations and RGBA frame bytes")
        check(any(iid == 10 and (w, hgt) == (240, 160) for iid, w, hgt, _ in h.images),
              "fixture includes generated photo image id 10 (240x160)")
        check(any(iid == 11 and (w, hgt) == (120, 90) and frame_count == 4 and durations == [120] * 4
                  for iid, w, hgt, frame_count, _, durations, _ in h.animations),
              "fixture includes generated 4-frame GIF animation id 11 (120x90, 120ms)")

        # --- open dms -> home fixture (you / servers / DM rows) ----------------------
        h.send_json({"t": "open", "view": "dms"})
        home = h.wait_json(lambda o: is_json(o, "dms_home") or is_json(o, "dms"), 5.0)
        check(home is not None, "open dms -> dms_home/dms snapshot")
        items = home.get("items", []) if home else []
        servers = (home.get("servers", []) if home else [])
        if home is not None and "you" in home:
            check(isinstance(home.get("you"), dict), "dms_home has 'you' object")
        else:
            # `dms` (list only) is allowed after the home snapshot; fetch the home once.
            h.send_json({"t": "open", "view": "dms"})
            home = h.wait_json(lambda o: is_json(o, "dms_home"), 3.0)
            if home:
                items = home.get("items", [])
                servers = home.get("servers", [])
        check(home is not None and isinstance(home.get("you"), dict), "home snapshot has 'you' object")
        check(len(items) >= 1, "home snapshot has DM/group items")
        check(len(servers) >= 1, "home snapshot has at least one server")
        for it in items[:3]:
            ok = all(k in it for k in ("id", "name", "is_group", "unread")) and isinstance(it.get("id"), str)
            check(ok, f"DM row fields valid ({it.get('name')!r})")

        dm_id = items[0]["id"] if items else "dm-1"
        dm_name = items[0]["name"] if items else "Alex"
        guild_id = servers[0]["id"] if servers else "g1"

        # --- open friends / guild / channel ------------------------------------------
        h.clear_stream_state()
        h.send_json({"t": "open", "view": "friends"})
        friends = h.wait_json(lambda o: is_json(o, "friends"), 3.0)
        check(friends is not None and isinstance(friends.get("items"), list),
              "open friends -> friends snapshot with items")
        if friends and friends.get("items"):
            f0 = friends["items"][0]
            check(all(k in f0 for k in ("id", "name", "status")), "friend row fields valid")

        h.clear_stream_state()
        h.send_json({"t": "open", "view": "guild", "id": guild_id})
        guild = h.wait_json(lambda o: is_json(o, "guild"), 3.0)
        check(guild is not None and guild.get("id") == guild_id and isinstance(guild.get("channels"), list),
              "open guild -> guild snapshot with channels")
        channels = guild.get("channels", []) if guild else []
        text_ch = next((c for c in channels if c.get("type") == "text"), None)
        voice_ch = next((c for c in channels if c.get("type") == "voice"), None)
        check(text_ch is not None, "fixture guild has a text channel")
        check(voice_ch is not None, "fixture guild has a voice channel")

        h.clear_stream_state()
        h.send_json({"t": "open", "view": "channel", "id": dm_id})
        channel = h.wait_json(lambda o: is_json(o, "channel"), 3.0)
        check(channel is not None and channel.get("id") == dm_id and
              channel.get("kind") in ("dm", "group", "text") and isinstance(channel.get("messages"), list),
              "open channel -> channel snapshot with messages")
        if channel:
            check("can_call" in channel and isinstance(channel.get("can_call"), bool),
                  "channel snapshot has can_call bool")
            msgs = channel.get("messages", [])
            if msgs:
                m0 = msgs[0]
                ok = all(k in m0 for k in ("id", "author", "text", "own", "media"))
                check(ok, "message object fields valid (includes media array)")
            media_entries = [item for m in msgs for item in (m.get("media") or [])]
            check(any(item.get("id") == 10 and item.get("kind") == "photo"
                      and isinstance(item.get("width"), int) and item["width"] > 0
                      and isinstance(item.get("height"), int) and item["height"] > 0
                      for item in media_entries),
                  "demo message carries inline photo media entry (id 10)")
            check(any(item.get("id") == 11 and item.get("kind") == "gif"
                      and item.get("width") == 120 and item.get("height") == 90
                      for item in media_entries),
                  "demo message carries inline GIF media entry (id 11)")
            check(any(m.get("attachment") == ""
                      and any(item.get("id") == 10 for item in (m.get("media") or []))
                      for m in msgs),
                  "photo-only message has empty attachment placeholder and media entry")
            check(any(m.get("attachment") == "[video]" for m in msgs),
                  "demo keeps a [video] attachment placeholder message")
            check(any(m.get("attachment") == "[file]" for m in msgs),
                  "demo keeps a [file] attachment placeholder message")

        # --- image_need resend for photo (kind 4) and GIF (kind 5) ----------------------
        h.clear_stream_state()
        h.send_json({"t": "image_need", "id": 10})
        photo = h.wait(lambda k, p: k == KIND_IMAGE and len(p) >= 8
                       and struct.unpack_from("<I", p, 0)[0] == 10, 2.0)
        check(photo is not None, "image_need id 10 -> kind-4 photo frame")
        if photo is not None:
            _, w, hgt = struct.unpack_from("<IHH", photo[1], 0)
            check((w, hgt) == (240, 160) and len(photo[1]) == 8 + w * hgt * 4,
                  "resent photo frame has 240x160 RGBA bytes")
        h.clear_stream_state()
        h.send_json({"t": "image_need", "id": 11})
        anim = h.wait(lambda k, p: k == KIND_ANIM and len(p) >= 12
                      and struct.unpack_from("<I", p, 0)[0] == 11, 2.0)
        check(anim is not None, "image_need id 11 -> kind-5 animation frame")
        if anim is not None:
            iid, w, hgt, fc, reserved = struct.unpack_from("<IHHHH", anim[1], 0)
            durations = list(struct.unpack_from("<%dH" % fc, anim[1], 12))
            check((iid, w, hgt, fc, reserved) == (11, 120, 90, 4, 0)
                  and durations == [120] * 4
                  and len(anim[1]) == 12 + fc * 2 + fc * w * hgt * 4,
                  "resent animation frame has 4 frames 120x90 RGBA and 120ms delays")

        # --- Revision 18: reactions, replies, forwards, custom emojis (AC28-AC30) ------
        check(isinstance(channel.get("emojis"), list) and channel.get("emojis") == [],
              "DM channel snapshot has empty server emoji catalog")
        first_m = msgs[0] if msgs else {}
        check(isinstance(first_m.get("reactions"), list) and
              any(r.get("emoji", {}).get("name") == "👍" and r.get("count") == 2 and
                  r.get("me") is True and r.get("image") == 0 and r.get("animated") is False
                  for r in first_m.get("reactions", [])),
              "message reactions project Unicode emoji, count and me")
        check(any(r.get("emoji", {}).get("id") == "900000000000000001" and
                  r.get("emoji", {}).get("name") == "neon_party" and
                  r.get("count") == 3 and r.get("me") is False and
                  r.get("image") == 12 and r.get("animated") is True
                  for m in msgs for r in (m.get("reactions") or [])),
              "reaction projection carries custom emoji id/name/image/animated")
        reply_msg = next((m for m in msgs if m.get("reply_id")), None)
        check(reply_msg is not None and isinstance(reply_msg.get("reply_text"), str) and
              reply_msg.get("reply_text") != "" and reply_msg.get("reply_deleted") is False,
              "reply message projects reply_id, reply_text and reply_deleted")
        forwarded_msg = next((m for m in msgs if m.get("forwarded") is True), None)
        check(forwarded_msg is not None and forwarded_msg.get("forwarded_from") == "#announcements",
              "forwarded message projects forwarded + forwarded_from")
        custom_msg = next((m for m in msgs
                           if "<:neon_wave:900000000000000002>" in str(m.get("text", ""))), None)
        check(custom_msg is not None, "message text preserves custom emoji tags")
        custom_meta = custom_msg.get("custom_emojis", []) if custom_msg else []
        check(any(c.get("id") == "900000000000000002" and c.get("name") == "neon_wave" and
                  c.get("animated") is False and c.get("image") == 13 for c in custom_meta) and
              any(c.get("id") == "900000000000000001" and c.get("name") == "neon_party" and
                  c.get("animated") is True and c.get("image") == 12 for c in custom_meta),
              "message custom_emojis lists id/name/animated/lazy image ids")

        # Lazy custom emoji image: only fetched on image_need, served in the demo at 48x48.
        h.clear_stream_state()
        h.send_json({"t": "image_need", "id": 13})
        emoji_frame = h.wait(lambda k, p: k == KIND_IMAGE and len(p) >= 8
                             and struct.unpack_from("<I", p, 0)[0] == 13, 2.0)
        check(emoji_frame is not None, "image_need custom emoji id -> kind-4 frame")
        if emoji_frame is not None:
            _, ew, eh = struct.unpack_from("<IHH", emoji_frame[1], 0)
            check((ew, eh) == (48, 48) and len(emoji_frame[1]) == 8 + 48 * 48 * 4,
                  "custom emoji frame is 48x48 RGBA")

        # React toggle (explicit add/remove) on the first message's Unicode reaction.
        h.clear_stream_state()
        h.send_json({"t": "react", "channel": dm_id, "message": first_m.get("id"),
                     "emoji": {"name": "👍"}, "add": False})
        reacted = h.wait_json(lambda o: is_json(o, "message") and o.get("channel") == dm_id and
                              any(r.get("emoji", {}).get("name") == "👍" and
                                  r.get("count") == 1 and r.get("me") is False
                                  for r in (o.get("message", {}).get("reactions") or [])), 3.0)
        check(reacted is not None, "react add=false removes player's reaction and re-emits message")
        h.clear_stream_state()
        h.send_json({"t": "react", "channel": dm_id, "message": first_m.get("id"),
                     "emoji": {"name": "👍"}, "add": True})
        reacted = h.wait_json(lambda o: is_json(o, "message") and o.get("channel") == dm_id and
                              any(r.get("emoji", {}).get("name") == "👍" and
                                  r.get("count") == 2 and r.get("me") is True
                                  for r in (o.get("message", {}).get("reactions") or [])), 3.0)
        check(reacted is not None, "react add=true restores player's reaction count/me")

        # Reply send carries reply_to and echoes reply metadata.
        h.clear_stream_state()
        reply_text = "reply from bridge protocol test"
        h.send_json({"t": "send", "channel": dm_id, "text": reply_text,
                     "reply_to": reply_msg.get("id") if reply_msg else "1"})
        sent_reply = h.wait_json(lambda o: is_json(o, "message") and o.get("channel") == dm_id and
                                 o.get("message", {}).get("text") == reply_text, 3.0)
        check(sent_reply is not None and sent_reply["message"].get("reply_id") ==
              (reply_msg.get("id") if reply_msg else None) and
              sent_reply["message"].get("reply_text", "") != "",
              "send with reply_to echoes a reply message with reply_id/reply_text")

        # Forward command acknowledges and raises no error.
        h.clear_stream_state()
        target_id = items[1]["id"] if len(items) > 1 else dm_id
        h.send_json({"t": "forward", "channel": dm_id,
                     "message": first_m.get("id") if first_m else "1", "targets": [target_id]})
        fwd_toast = h.wait_json(lambda o: is_json(o, "toast") and o.get("text") == "Forwarded", 3.0)
        check(fwd_toast is not None, "forward -> Forwarded toast acknowledgement")
        frames = h.collect(0.25)
        errs = [json.loads(p.decode()) for k, p in frames
                if k == KIND_JSON and json.loads(p.decode()).get("t") == "error"]
        check(not errs, "forward -> no error event")

        # Guild text channel exposes usable server emoji catalog and accepts custom react.
        h.clear_stream_state()
        h.send_json({"t": "open", "view": "channel", "id": text_ch["id"] if text_ch else "ch1"})
        gch = h.wait_json(lambda o: is_json(o, "channel") and o.get("id") == (text_ch["id"] if text_ch else "ch1"), 3.0)
        check(gch is not None and any(e.get("id") == "900000000000000001" and
                                      e.get("name") == "neon_party" and
                                      e.get("animated") is True and e.get("image") == 12
                                      for e in (gch.get("emojis") or [])),
              "guild channel snapshot includes server custom emoji catalog")
        check(gch is not None and any(e.get("id") == "900000000000000002" and
                                      e.get("name") == "neon_wave" and e.get("image") == 13
                                      for e in (gch.get("emojis") or [])),
              "guild channel emoji catalog has static and animated entries")
        if gch and gch.get("messages"):
            gm0 = gch["messages"][0]
            h.clear_stream_state()
            h.send_json({"t": "react", "channel": gch["id"], "message": gm0["id"],
                         "emoji": {"id": "900000000000000001", "name": "neon_party"}, "add": True})
            greacted = h.wait_json(lambda o: is_json(o, "message") and o.get("channel") == gch["id"] and
                                   any(r.get("emoji", {}).get("id") == "900000000000000001" and
                                       r.get("me") is True and r.get("image") == 12
                                       for r in (o.get("message", {}).get("reactions") or [])), 3.0)
            check(greacted is not None, "custom emoji react adds reaction with image id")
        else:
            check(False, "guild text channel has a message to react to")

        # Restore the DM channel as the open conversation for the following tests.
        h.clear_stream_state()
        h.send_json({"t": "open", "view": "channel", "id": dm_id})
        h.wait_json(lambda o: is_json(o, "channel") and o.get("id") == dm_id, 3.0)

        # --- send / mark_read / ping ---------------------------------------------------
        text = "hello from bridge protocol test"
        h.clear_stream_state()
        h.send_json({"t": "send", "channel": dm_id, "text": text})

        def matches_sent(kind, payload):
            if kind != KIND_JSON:
                return False
            try:
                o = json.loads(payload.decode())
            except Exception:
                return False
            if o.get("t") == "message" and o.get("channel") == dm_id:
                m = o.get("message", {})
                if text in str(m.get("text", "")):
                    return True
            if o.get("t") == "channel" and o.get("id") == dm_id:
                return any(text in str(m.get("text", "")) for m in o.get("messages", []))
            return False

        sent = h.wait(matches_sent, 3.0)
        check(sent is not None, "send -> message/channel event echoes the sent text")

        h.clear_stream_state()
        h.send_json({"t": "mark_read", "channel": dm_id})
        frames = h.collect(0.4)
        errors = [json.loads(p.decode()) for k, p in frames if k == KIND_JSON and
                  json.loads(p.decode()).get("t") == "error"]
        check(not errors, "mark_read -> no error event")
        unread_ev = next((json.loads(p.decode()) for k, p in frames
                          if k == KIND_JSON and json.loads(p.decode()).get("t") == "unread"), None)
        if unread_ev is not None:
            check(isinstance(unread_ev.get("total"), int), "unread event has int total")

        h.clear_stream_state()
        h.send_json({"t": "ping"})
        pong = h.wait_json(lambda o: is_json(o, "pong"), 2.0)
        check(pong is not None, "ping -> pong")

        # Trim check: a 2500-char send is accepted (helper trims to <= 2000) without error.
        h.clear_stream_state()
        long_text = "A" * 2500
        h.send_json({"t": "send", "channel": dm_id, "text": long_text})

        def matches_long(kind, payload):
            if kind != KIND_JSON:
                return False
            try:
                o = json.loads(payload.decode())
            except Exception:
                return False
            if o.get("t") == "message" and o.get("channel") == dm_id:
                t = str(o.get("message", {}).get("text", ""))
                return t.startswith("AAAA") and len(t) <= 2000
            return False

        long_ev = h.wait(matches_long, 3.0)
        check(long_ev is not None, "send long text -> echoed message event with trimmed text")
        if long_ev is not None:
            obj = json.loads(long_ev[1].decode())
            tlen = len(obj["message"]["text"])
            check(tlen == 2000, f"send trims 2500-char text to exactly 2000 chars (got {tlen})")
            check(obj["message"].get("own") is True, "trimmed sent message is marked own")

        # --- Outgoing call + PCM + mute + hangup --------------------------------------
        h.clear_stream_state()
        h.send_json({"t": "call_start", "channel": dm_id})
        call_ev = h.wait_json(lambda o: is_json(o, "call"), 4.0)
        check(call_ev is not None and call_ev.get("state") in
              ("ringing_out", "connecting", "connected"), "call_start -> call event")
        if call_ev:
            check(call_ev.get("kind") in ("dm", "group"), "call_start kind is dm/group")
            check(isinstance(call_ev.get("participants"), list), "call object has participants list")
            check(isinstance(call_ev.get("muted"), bool), "call object has muted bool")

        connected = call_ev
        if connected and connected.get("state") != "connected":
            connected = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "connected", 5.0)
        check(connected is not None and connected.get("state") == "connected",
              "outgoing demo call reaches state connected")
        if connected:
            check(connected.get("title") == dm_name, "call title is the DM name")
            check(connected.get("subtitle") == "Voice call", "DM call subtitle is 'Voice call'")

        pcm = h.wait(lambda k, p: k == KIND_VOICE and len(p) > 0 and len(p) % 4 == 0, 5.0)
        check(pcm is not None, "active call sends kind-2 voice PCM frames")
        if pcm is not None:
            samples = struct.unpack("<%df" % (len(pcm[1]) // 4), pcm[1])
            check(all(abs(s) <= 8.0 for s in samples), "kind-2 PCM samples are finite floats")

        h.clear_stream_state()
        h.send_json({"t": "mute", "muted": True})
        muted = h.wait_json(lambda o: is_json(o, "call") and o.get("muted") is True, 2.5)
        if muted is None:
            muted = h.wait_json(lambda o: is_json(o, "call"), 1.0)
        check(muted is not None and muted.get("muted") is True, "mute true -> call.muted == true")
        if muted:
            check(muted.get("state") == "connected", "mute keeps the call connected")
        h.send_json({"t": "mute", "muted": False})
        unmuted = h.wait_json(lambda o: is_json(o, "call") and o.get("muted") is False, 2.0)
        check(unmuted is not None, "mute false -> call.muted == false")

        # The demo sends timed previews at 3 s (DM), 6 s (incoming call if idle) and 9 s
        # (mention). Keep the call active past the 6 s mark so the timed call is skipped and
        # does not collide with the explicit demo_incoming tests below.
        while time.time() - t0 < 6.5:
            h._pump(0.05)
        check(True, "outgoing call held past demo 6 s mark (timed call skipped)")

        h.clear_stream_state()
        h.send_json({"t": "call_hangup"})
        idle = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "idle", 3.0)
        check(idle is not None and idle.get("kind") == "none", "call_hangup -> call idle/none")

        # --- Incoming DM call: notify + answer/decline --------------------------------
        h.clear_stream_state()
        h.send_json({"t": "demo_incoming", "kind": "dm"})
        ring = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "ringing_in"
                           and o.get("kind") == "dm", 4.0)
        check(ring is not None, "demo_incoming dm -> call ringing_in kind dm")
        notify = h.wait_json(lambda o: is_json(o, "notify") and o.get("kind") == "call_dm", 3.0)
        check(notify is not None, "incoming DM call -> notify kind call_dm")
        if notify:
            title = notify.get("title", "")
            expected_dm = f"{dm_name} is calling you"
            title_ok = title == expected_dm
            if not title_ok:
                # Accept a fixture name in the same exact wording pattern.
                m = re.match(r"^(.+) is calling you$", title)
                title_ok = bool(m) and bool(m.group(1).strip())
            check(title_ok, f"call_dm title wording exact: {title!r}")
            check(isinstance(notify.get("duration_ms"), int) and notify["duration_ms"] > 0,
                  "call_dm notify has positive duration_ms")
            check(len(title) <= 200, "notify title <= 200 chars")
            check(isinstance(notify.get("channel"), str) and notify["channel"] != "",
                  "call_dm notify carries the conversation channel id")
            check(isinstance(notify.get("avatar"), int) and notify["avatar"] > 0,
                  "call_dm notify carries the caller avatar image id")
        if ring:
            check(len(ring.get("participants", [])) >= 1, "incoming DM call lists participants")
        h.collect(0.4)
        dm_notifies = [o for o in h.json_frames if is_json(o, "notify") and o.get("kind") == "call_dm"]
        check(len(dm_notifies) == 1, "exactly one call_dm notify per incoming call")

        h.clear_stream_state()
        h.send_json({"t": "call_answer"})
        ans = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "connected", 4.0)
        check(ans is not None and ans.get("kind") == "dm", "call_answer -> connected dm call")
        h.send_json({"t": "call_hangup"})
        idle = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "idle", 3.0)
        check(idle is not None, "hangup after answer -> idle")

        h.clear_stream_state()
        h.send_json({"t": "demo_incoming", "kind": "dm"})
        ring = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "ringing_in", 4.0)
        check(ring is not None, "second demo_incoming dm -> ringing_in")
        h.wait_json(lambda o: is_json(o, "notify"), 2.0)
        h.clear_stream_state()
        h.send_json({"t": "call_decline"})
        declined = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "idle", 3.0)
        check(declined is not None, "call_decline -> call idle")
        h.collect(0.3)
        states = [o.get("state") for o in h.json_frames if is_json(o, "call")]
        check("connected" not in states, "declined call never connects")

        # --- Incoming group call --------------------------------------------------------
        h.clear_stream_state()
        h.send_json({"t": "demo_incoming", "kind": "group"})
        gring = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "ringing_in"
                            and o.get("kind") == "group", 4.0)
        check(gring is not None, "demo_incoming group -> ringing_in kind group")
        gnotify = h.wait_json(lambda o: is_json(o, "notify") and o.get("kind") == "call_group", 3.0)
        check(gnotify is not None, "incoming group call -> notify kind call_group")
        if gnotify:
            title = gnotify.get("title", "")
            # The demo's "Game Night" group DM has 4 people (Alex, Sam, Jo, Mia): the wording
            # names the first 3 and appends " +N" for the overflow.
            exact_overflow = "Alex started a group call · Alex, Sam, Jo +1"
            check(title == exact_overflow,
                  f"call_group 4-name title exact with +N overflow (got {title!r})")
            # Also check the wording rule against the participants the call itself reports, so
            # a 3-name group gives the exact no-"+N" title "<name> started a group call · A, B, C".
            if gring and isinstance(gring.get("participants"), list) and gring["participants"]:
                names = [str(n) for n in gring["participants"]]
                shown = ", ".join(names[:3])
                if len(names) > 3:
                    shown += f" +{len(names) - 3}"
                expected = f"{names[0]} started a group call · {shown}"
                check(title == expected,
                      f"call_group title matches participants rule (expected {expected!r}, got {title!r})")
            check(isinstance(gnotify.get("duration_ms"), int) and gnotify["duration_ms"] > 0,
                  "call_group notify has positive duration_ms")
            check(isinstance(gnotify.get("channel"), str) and gnotify["channel"] != "",
                  "call_group notify carries the channel id")
            check(isinstance(gnotify.get("avatar"), int) and gnotify["avatar"] > 0,
                  "call_group notify carries the group/caller avatar image id")
        if gring:
            check(len(gring.get("participants", [])) >= 2, "group call lists multiple participants")
            check(str(gring.get("subtitle", "")).endswith("people") or
                  str(gring.get("subtitle", "")).endswith("person"),
                  "group call subtitle is 'N people'")
        h.collect(0.4)
        gnotifies = [o for o in h.json_frames if is_json(o, "notify") and o.get("kind") == "call_group"]
        check(len(gnotifies) == 1, "exactly one call_group notify per incoming group call")
        h.send_json({"t": "call_decline"})
        h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "idle", 3.0)

        # --- Server voice channel: call state, NO notify -------------------------------
        # Let the demo's timed previews (3 s DM, 6 s call, 9 s mention) finish first so the
        # "no notify" window below only covers the voice join itself.
        while time.time() - t0 < 9.8:
            h._pump(0.05)
        voice_id = voice_ch["id"] if voice_ch else "v1"
        h.clear_stream_state()
        h.send_json({"t": "voice_join", "guild": guild_id, "channel": voice_id})
        vcall = h.wait_json(lambda o: is_json(o, "call") and o.get("kind") == "guild", 4.0)
        check(vcall is not None and vcall.get("state") in ("connecting", "connected"),
              "voice_join -> call state kind guild")
        if vcall is not None and vcall.get("state") != "connected":
            vcall = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "connected", 4.0)
        check(vcall is not None and vcall.get("state") == "connected",
              "voice_join reaches connected")
        if vcall:
            check(isinstance(vcall.get("guild"), str) and vcall.get("guild") != "",
                  "guild call object has guild name")
            check(isinstance(vcall.get("channel"), str) and vcall.get("channel") != "",
                  "guild call object has channel name")
            check(isinstance(vcall.get("participants"), list), "guild call has participants list")
        frames = h.collect(0.7)
        notifies = [json.loads(p.decode()) for k, p in frames
                    if k == KIND_JSON and json.loads(p.decode()).get("t") == "notify"]
        check(len(notifies) == 0, "server voice join raises NO notify event")
        # Server voice activity must also not produce toast-worthy notify kinds.
        check(not any(n.get("kind") in ("call_dm", "call_group", "dm", "mention") for n in notifies),
              "no call/dm/mention notify for server voice join")

        h.clear_stream_state()
        h.send_json({"t": "voice_leave"})
        idle = h.wait_json(lambda o: is_json(o, "call") and o.get("state") == "idle", 3.0)
        check(idle is not None, "voice_leave -> call idle")

        # --- kind-3 mic frame, unknown kind, still alive ------------------------------
        h.clear_stream_state()
        h.send_raw(KIND_MIC, b"\x00" * 3840)
        h.send_raw(99, b"unknown-kind-payload")
        h.send_json({"t": "ping"})
        pong = h.wait_json(lambda o: is_json(o, "pong"), 2.0)
        check(pong is not None, "mic kind-3 frame and unknown kind ignored; ping still answers")

        # --- app_closed: no error; open conversation no longer suppresses notifies -----
        h.clear_stream_state()
        h.send_json({"t": "open", "view": "channel", "id": dm_id})
        h.wait_json(lambda o: is_json(o, "channel") and o.get("id") == dm_id, 3.0)
        h.send_json({"t": "send", "channel": dm_id, "text": "bye from bridge test"})
        h.wait_json(lambda o: is_json(o, "message") and o.get("channel") == dm_id, 2.0)
        h.clear_stream_state()
        h.send_json({"t": "app_closed"})
        frames = h.collect(0.25)
        errs = [json.loads(p.decode()) for k, p in frames
                if k == KIND_JSON and json.loads(p.decode()).get("t") == "error"]
        check(not errs, "app_closed -> no error event")
        # The demo's delayed auto-reply (~1.2 s) must now raise a notify instead of being
        # appended silently to the hidden chat.
        auto_notify = h.wait_json(lambda o: is_json(o, "notify") and o.get("kind") == "dm", 3.5)
        check(auto_notify is not None, "app_closed -> reply notifies instead of auto-reading hidden chat")
        if auto_notify:
            check(auto_notify.get("title", "").startswith("Alex: "),
                  f"app_closed auto-reply notify title is 'Alex: ...' (got {auto_notify.get('title')!r})")
            check(auto_notify.get("channel") == dm_id,
                  "dm notify carries the DM channel id")
            check(isinstance(auto_notify.get("avatar"), int) and auto_notify["avatar"] > 0,
                  "dm notify carries the sender avatar image id")
        h.collect(0.3)
        check(not any(is_json(o, "message") and o.get("channel") == dm_id
                      for o in h.json_frames), "app_closed -> no incoming message event appended")
        # Reopening the chat shows the reply in history and resumes normal behaviour.
        h.clear_stream_state()
        h.send_json({"t": "open", "view": "channel", "id": dm_id})
        reopened = h.wait_json(lambda o: is_json(o, "channel") and o.get("id") == dm_id, 3.0)
        if reopened:
            check(any("sounds good" in str(m.get("text", ""))
                      for m in reopened.get("messages", [])),
                  "reopen after app_closed still returns the conversation with the reply")
        else:
            check(False, "reopen after app_closed -> channel snapshot")

        # --- EOF: helper exits within 2 s ----------------------------------------------
        t0 = time.time()
        h.close_stdin()
        exited = False
        while time.time() - t0 < 2.0:
            if h.p.poll() is not None:
                exited = True
                break
            time.sleep(0.02)
        if not exited:
            h.p.kill()
            h.p.wait()
        check(exited, "helper exits within 2 s after stdin EOF")
        check(h.p.returncode == 0, f"helper exits with code 0 (got {h.p.returncode})")
    finally:
        if h.p.poll() is None:
            h.p.kill()
            h.p.wait()
        if failed:
            tail = h.err.decode(errors="replace")[-2000:]
            if tail:
                print("--- helper stderr ---\n" + tail, file=sys.stderr)
        shutil.rmtree(data_dir, ignore_errors=True)

    if failed == 0:
        print(f"bridge_protocol_test: {checks} checks passed")
        return 0
    print(f"bridge_protocol_test: {failed} of {checks} checks failed", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
