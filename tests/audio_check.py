#!/usr/bin/env python3
"""audio_check.py <json from audio_test> <packet file> aac|g711a — verification. Decodes with ffmpeg."""
import json, struct, subprocess, sys

j = json.load(open(sys.argv[1]))
aac, rate = sys.argv[3] == "aac", j["rate"]
fmt = ["-f", "aac"] if aac else ["-f", "alaw", "-ar", "8000", "-ac", "1"]
raw = subprocess.run(["ffmpeg", "-v", "error", *fmt, "-i", sys.argv[2], "-f", "s16le", "-"],
                     capture_output=True, check=True).stdout
x = struct.unpack("<%dh" % (len(raw) // 2), raw)
bad = []


def need(ok, what):
    if not ok:
        bad.append(what)


# Tone onsets in the decoded audio by packet timestamps: must fall on whole seconds of the input.
on, last = [], -rate
for i, v in enumerate(x):
    if abs(v) > 2000:
        if i - last > rate // 5:
            on.append((j["pts0"] / 1e6 + i / rate))
        last = i
print("tones, s:", " ".join("%.4f" % t for t in on))
need([round(t) for t in on][:3] == [1, 2, 4], "the 3 s tone is not muted, or a tone is extra or missing")
need(all(abs(t - round(t)) < 0.004 for t in on), "timestamps differ from the sound by more than 4 ms")
i = round((on[0] - j["pts0"] / 1e6 + 0.015) * rate)      # middle of the tone: AAC has an overshoot on the attack
seg = x[i:i + rate // 40]
rms = (sum(v * v for v in seg) / len(seg)) ** 0.5
print("tone RMS %.0f of 5657" % rms)
need(5000 < rms < 6300, "level")
step = 1024 if aac else 320
need(abs(j["span"] - (j["packets"] - 1) * step * 1e6 / rate) < 2000, "timestamp step")
need(j["gain"] == 7 and j["status"]["mic_gain"] == 7, "mic_gain on the fly")
need(j["rec_on"] == (1 if aac else 0), "audio_rec_on")
need(j["drained"] >= j["packets"] - 4 if aac else j["drained"] == 0, "packets to file")
need(j["status"]["state"] == "running" and not j["status"]["send_errors"] and j["status"]["muted_frames"], "status")
if bad:
    print(json.dumps(j))
    sys.exit("audio %s: %s" % (sys.argv[3], "; ".join(bad)))
print("ok  audio %s: %d packets" % (sys.argv[3], j["packets"]))
