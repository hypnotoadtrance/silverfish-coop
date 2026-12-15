"""Opt-in visual evidence for isolated, rendered Silverfish tests. No desktop capture."""
import argparse
from bisect import bisect_right
from hashlib import file_digest
from html import escape
import json
import math
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

FPS = 5
PERIOD = 1_000_000_000 // FPS
LIMIT = 10_000_000_000
RESERVE = 2_000_000_000  # Two 640x480 PNG sequences, up to 600 images each, plus encode.
WEEK = 7 * 86400
MOVIE = "review.mp4"
INDEX = "review.mp4.json"
TIMING = "review-timing.json"


def _write(path, data):
    tmp = path.with_suffix(".tmp")
    with tmp.open("x", encoding="utf-8") as stream:
        json.dump(data, stream, indent=2, allow_nan=False)
    tmp.replace(path)


def _hash(path):
    with path.open("rb") as file:
        return file_digest(file, "sha256").hexdigest()


def _regular(path):
    return path.is_file() and path.resolve(strict=True) == path and path.stat().st_nlink == 1


def maintain(root, *, now=None):
    """Only reviewed recordings with an intact, matching receipt can age out."""
    now = time.time() if now is None else now
    # Count interrupted takes as well as published videos. Never auto-delete
    # source images from an interrupted or failed encode.
    total = sum(path.stat().st_size for timing in root.glob("*/review-timing.json")
                if _regular(timing) and not (timing.parent / INDEX).exists()
                for role in ("host", "guest")
                for _, path in _frames(timing.parent, role, 0, 2**63-1))
    for video in root.glob("*/" + MOVIE):
        if not _regular(video):
            continue
        receipt = video.with_name(INDEX)
        if _regular(receipt) and now - video.stat().st_mtime >= WEEK:
            row = json.loads(receipt.read_text(encoding="utf-8"))
            if (row.get("case") == video.parent.name and row.get("disposition") == "reviewed"
                    and row.get("sha256") == _hash(video)):
                video.unlink()
                player = video.with_name("review.html")
                if _regular(player) and player.read_bytes().startswith(b"<!doctype html><!-- Silverfish test review -->"):
                    player.unlink()
                continue
        total += video.stat().st_size
    return total


def disposition(case, state, note):
    video = case / MOVIE
    receipt = case / INDEX
    if not _regular(receipt) or not _regular(video) or not note.strip():
        raise ValueError("An intact clip, receipt and review finding are required")
    row = json.loads(receipt.read_text(encoding="utf-8"))
    if row["case"] != case.name or _hash(video) != row["sha256"]:
        raise ValueError("Clip identity changed")
    if state == "reviewed" and row["disposition"] == "protected":
        raise ValueError("Use resolved to release a protected clip")
    row["disposition"] = "protected" if state == "protected" else "reviewed"
    row.setdefault("findings", []).append({"action": state, "note": note.strip(), "time": time.time()})
    _write(receipt, row)
    player_page(case, row)


def player_page(case, row):
    def cue(seconds, label):
        target = min(max(float(seconds), 0), row["duration"] - 1 / FPS)
        return f'<button data-time="{target:.3f}">{target:.1f}s &nbsp; {escape(label)}</button>'

    markers = "".join(cue(event["seconds"], event["label"]) for event in row["markers"])
    stats = " · ".join(f'{escape(role.title())} {view["samples"]} samples, '
                       f'{view["held_frames"]} held, {view["blank_frames"]} blank'
                       for role, view in row["views"].items())
    findings = "".join(f'<p>{escape(note["note"])}</p>' for note in row.get("findings", []))
    page = """<!doctype html><!-- Silverfish test review -->
<meta charset=utf-8><meta name=viewport content="width=device-width,initial-scale=1">
<title>Silverfish | Pair replay</title>
<style>
body{max-width:1280px;margin:3vh auto;padding:0 2vw;background:#15120f;color:#efe2cd;font:16px/1.5 system-ui}
header,nav{display:flex;align-items:center;gap:8px;flex-wrap:wrap}
header{justify-content:space-between} h1{font:600 20px monospace;letter-spacing:2px}
video{width:100%;background:black} button,a,h1{color:#ffc261}
button{background:#322618;border:0;border-left:3px solid #a87026;padding:9px 13px;cursor:pointer}
button:is(:hover,:focus){background:#ffbd49;color:#211911}
small{color:#c6b9a7}nav{margin:12px 0} p{max-width:90ch}
</style>
""" + f"""<header><h1>SILVERFISH / PAIR REPLAY</h1>
<small>{escape(row['case'])} · Script {'passed' if row['passed'] else 'failed'} · {escape(row['disposition'])}</small></header>
<video controls preload="auto" src="{MOVIE}"></video>
<nav><button data-step="-1">Previous frame</button><button data-step="1">Next frame</button>
{cue(row['duration']-15, 'Last 15 seconds')} <a href="{INDEX}">Timing and checksums</a></nav>
<small>{stats} · {FPS} fps sampled · Muted</small>
<nav>{markers}</nav>{findings}
<script>
const video=document.querySelector('video');
for(const b of document.querySelectorAll('button')) b.onclick=()=>{{
 video.pause();
 const time=b.dataset.time ?? (video.currentTime + Number(b.dataset.step)/{FPS});
 video.currentTime=Math.min(Math.max(0,Number(time)),{row['duration']-1/FPS});
}};
</script>"""
    temp = case / "review.html.tmp"
    with temp.open("x", encoding="utf-8") as file:
        file.write(page)
    temp.replace(case / "review.html")


def _frames(case, role, start, stop):
    folder = case / role / "titles/local/game-user/Saved/Screenshots"
    found = []
    for path in folder.glob("*/*.png"):
        if not re.fullmatch(r"ScreenShot[0-9]+\.png", path.name, re.I) or not _regular(path):
            continue
        stamp = path.stat().st_mtime_ns
        if start <= stamp <= stop:
            found.append((stamp, path))
    return sorted(found)


def sequence(stamps, origin, count):
    """Hold the latest sample for at most a second. Never show a future view."""
    result = []
    for frame in range(count):
        tick = origin + frame * PERIOD
        index = bisect_right(stamps, tick) - 1
        result.append(index if index >= 0 and tick - stamps[index] < 5 * PERIOD else None)
    return result


def _stream(case, role, frames, origin, count, playlist):
    stamps = [stamp for stamp, _ in frames]
    indices = sequence(stamps, origin, count)
    gaps = []
    with playlist.open("x", encoding="utf-8") as stream:
        for i, index in enumerate(indices):
            # Blank intervals are masked in the output filter, including before first sample.
            if index is None:
                if gaps and gaps[-1][1] == i - 1:
                    gaps[-1][1] = i
                else:
                    gaps.append([i, i])
            path = frames[index or 0][1].relative_to(case).as_posix()
            stream.write(f"file '{path}'\n")
    filters = ["setpts=PTS-STARTPTS", "scale=640:480:force_original_aspect_ratio=decrease",
               "pad=640:480:(ow-iw)/2:(oh-ih)/2", "setsar=1"]
    font = "fontfile='C\\:/Windows/Fonts/consola.ttf':fontcolor=white:fontsize=18"
    if gaps:
        missing = "+".join(f"between(n,{a},{b})" for a, b in gaps)
        filters.extend([f"drawbox=c=black:t=fill:enable='{missing}'",
                        f"drawtext={font}:text='No sample':x=(w-tw)/2:y=(h-th)/2:enable='{missing}'"])
    filters.extend(["pad=640:512:0:32", f"drawtext={font}:text='{role.upper()}   %{{pts\\:hms}}':x=12:y=6"])
    info = {"samples": len(stamps), "blank_frames": indices.count(None),
            "held_frames": sum(a == b and a is not None for a, b in zip(indices, indices[1:])),
            "sample_ms": [round((stamp-origin)/1e6) for stamp in stamps]}
    return ",".join(filters), info


def coverage_error(available, timing):
    if len(available) != 2:
        return "Incomplete pair. Saved the available view for review."
    if timing["passed"] and timing["markers"]:
        # The stop marker precedes process teardown and encoding. A capped or
        # interrupted recorder must not masquerade as proof of the final step.
        stop = timing["markers"][-1][0]
        for role, frames in available.items():
            if frames[-1][0] < stop - 5 * PERIOD:
                return f"{role} recording ended before the final check"
    return None


def _trim_interrupted(role_frames):
    # A game stopped during its final screenshot can leave a partial PNG.
    # Retain that file for inspection and check coverage using actual samples.
    interrupted = {}
    for role, frames in role_frames.items():
        if not frames:
            continue
        stamp, path = frames[-1]
        with path.open("rb") as source:
            if source.seek(0, 2) >= 20:
                source.seek(-12, 2)
                if source.read() == b"\0\0\0\0IEND\xaeB\x60\x82":
                    continue
        interrupted[role] = {"file": path.name, "time_ns": stamp}
        frames.pop()
    return interrupted


def encode(case):
    timing = json.loads((case / TIMING).read_text(encoding="utf-8"))
    if (case / MOVIE).exists() or (case / INDEX).exists() or timing["case"] != case.name:
        raise ValueError("Review already published or wrong case directory")
    role_frames = {role: _frames(case, role, timing["start"], timing["stop"]) for role in ("host", "guest")}
    interrupted = _trim_interrupted(role_frames)
    available = {role: frames for role, frames in role_frames.items() if frames}
    if not available:
        raise RuntimeError("No isolated screenshots. Check the review fixture and rendered launch flags.")
    origin = min(frames[0][0] for frames in available.values())
    last = max(frames[-1][0] for frames in available.values())
    count = math.ceil((last - origin) / PERIOD) + 1
    # Each isolated process records at most 600 samples. The multi-map
    # route takes one every 300 ms, other fixtures every 200 ms.
    limit = 185 if (case / "pair/campaign-enabled.json").is_file() else 125
    if count > limit * FPS or count < 2:
        raise RuntimeError("Missing or inconsistent video timestamps")
    error = coverage_error(available, timing)
    receipt = dict(timing, interrupted=interrupted, fps=FPS, duration=count/FPS, views={}, origin_ns=origin, coverage_error=error,
                   disposition="unreviewed" if timing["passed"] and not error else "protected")
    receipt["markers"] = [{"label": label, "seconds": round((stamp-origin)/1e9, 3)}
                          for stamp, label in timing["markers"]]
    args = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-xerror", "-nostdin", "-n"]
    filters = []
    # The playlist lives directly in the case so FFmpeg can enforce safe relative paths.
    playlists = []
    try:
        for index, (role, frames) in enumerate(available.items()):
            path = case / f"{role}.ffconcat"
            graph, receipt["views"][role] = _stream(case, role, frames, origin, count, path)
            playlists.append(path)
            args.extend(["-r", str(FPS), "-f", "concat", "-safe", "1", "-i", path.name])
            filters.append(f"[{index}:v]{graph}[{role}]")
        output = next(iter(available))
        if len(available) == 2:
            filters.append("[host][guest]hstack=inputs=2[pair]")
            output = "pair"
        args.extend(["-filter_complex", ";".join(filters), "-map", f"[{output}]", "-an",
                     "-c:v", "libx264", "-preset", "veryfast", "-crf", "17", "-pix_fmt", "yuv420p",
                     "-movflags", "+faststart"])
        with tempfile.TemporaryDirectory(dir=case) as tmp:
            video = Path(tmp) / MOVIE
            subprocess.run([*args, str(video)], cwd=case, check=True, timeout=120)
            checked = subprocess.check_output(
                ["ffprobe", "-v", "error", "-count_frames", "-show_streams", "-of", "json", str(video)],
                timeout=60)
            track, = json.loads(checked)["streams"]
            if (track["codec_name"] != "h264" or int(track["nb_read_frames"]) != count
                    or track["width"] != 640 * len(available) or track["height"] != 512):
                raise RuntimeError("Encoded video does not match the requested timeline")
            receipt.update(sha256=_hash(video), bytes=video.stat().st_size)
            video.rename(case / MOVIE)
            _write(case / INDEX, receipt)
    finally:
        for path in playlists:
            path.unlink(missing_ok=True)
    for frames in available.values():
        for stamp, path in frames:
            if _regular(path) and path.stat().st_mtime_ns == stamp:
                path.unlink()
    player_page(case, receipt)
    return receipt


class Review:
    def __init__(self, case, enabled):
        self.case = case
        self.enabled = enabled
        self.markers = []

    def start(self):
        if not self.enabled:
            return
        if not all(shutil.which(tool) for tool in ("ffmpeg", "ffprobe")):
            raise RuntimeError("FFmpeg and ffprobe required for --review-video")
        if maintain(self.case.parent) + RESERVE > LIMIT or shutil.disk_usage(self.case).free < RESERVE:
            raise RuntimeError("Insufficient review storage. Check protected and unreviewed clips.")
        self.started = time.time_ns()
        self.mark("Launch isolated pair")

    def mark(self, label):
        if self.enabled:
            self.markers.append((time.time_ns(), label[:120]))

    def finish(self, proof):
        if not proof.get("processes_stopped"):
            raise RuntimeError("Stop the isolated processes before encoding")
        timing = dict(case=self.case.name, start=self.started, stop=time.time_ns(), markers=self.markers,
                      archive_sha256=proof["archive_sha256"], passed=proof["verified"], pids=proof["pids"])
        _write(self.case / TIMING, timing)
        result = encode(self.case)
        print(self.case / MOVIE, flush=True)
        if result["coverage_error"]:
            raise RuntimeError(result["coverage_error"])
        return {"file": MOVIE, "index": INDEX, "sha256": result["sha256"]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case", type=Path)
    parser.add_argument("action", choices=["encode", "protected", "reviewed", "resolved"])
    parser.add_argument("--note", default="")
    args = parser.parse_args()
    case = args.case.resolve(strict=True)
    if args.action == "encode":
        encode(case)
    else:
        disposition(case, args.action, args.note)
