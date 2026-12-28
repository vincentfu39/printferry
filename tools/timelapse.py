#!/usr/bin/env python3
"""Take one photo per layer while PrintFerry prints, and make a video at the end.
每印一層拍一張照片，印完後做成影片。在電腦上執行，不影響列印。

    PRINTFERRY_KEY=<API key> python3 timelapse.py http://printferry.local http://<camera>/capture

Needs only Python 3.8+. The video needs ffmpeg; without it the photos are kept.
"""
import argparse, http.client, json, os, re, shutil, subprocess, sys, tempfile, time, urllib.error, urllib.request
from pathlib import Path


def get(url, headers=None, limit=20 << 20):
    with urllib.request.urlopen(urllib.request.Request(url, headers=headers or {}), timeout=10) as r:
        data = r.read(limit + 1)
    if len(data) > limit:
        raise ValueError("answer is too large (is this a video stream?)")
    return data


def photo(url):
    # 影片串流不會結束，先看開頭再決定要不要收完
    with urllib.request.urlopen(url, timeout=10) as r:
        head = r.read(3)
        if head != b"\xff\xd8\xff":
            raise ValueError("the camera did not return a JPEG picture; use its snapshot URL")
        data = head + r.read(20 << 20)
    if b"\xff\xd9" not in data[-64:]:
        raise ValueError("the picture arrived incomplete")
    return data


def video(folder, fps, keep):
    frames = sorted(folder.glob("frame_*.jpg"))
    if len(frames) < 2:
        return print(f"Only {len(frames)} photo(s), no video made.")
    if not shutil.which("ffmpeg"):
        return print(f"ffmpeg not found. Photos are in {folder}")
    out, n = folder.parent / (folder.name + ".mp4"), 1
    while out.exists():                          # 不蓋掉以前的影片
        n += 1
        out = folder.parent / f"{folder.name}_{n}.mp4"
    part = folder / "video.part.mp4"
    # 一張一張送進去：中間缺號也不會停在那裡
    with tempfile.TemporaryFile() as log:
        r = subprocess.Popen(["ffmpeg", "-loglevel", "error", "-nostats", "-progress", "pipe:1", "-y", "-f", "image2pipe", "-c:v", "mjpeg", "-framerate", str(fps), "-i", "pipe:0",
                              "-vf", "scale=trunc(iw/2)*2:trunc(ih/2)*2", "-pix_fmt", "yuv420p", str(part)], stdin=subprocess.PIPE, stdout=log)
        try:
            with r.stdin:
                for f in frames:
                    r.stdin.write(f.read_bytes())
        except OSError as e:
            print(f"The video was interrupted: {e}")
            r.kill()
        code = r.wait()
        log.seek(0)
        made = re.findall(rb"^frame=\s*(\d+)", log.read(), re.M)
    if code or not made or int(made[-1]) != len(frames):      # 張數不對就留著照片
        part.unlink(missing_ok=True)
        return print(f"The video is not complete. Photos are in {folder}")
    part.replace(out)
    print(f"Video: {out}")
    if not keep:
        for f in frames:
            f.unlink()
        try:
            folder.rmdir()
        except OSError:
            pass


def main():
    p = argparse.ArgumentParser(description="One photo per layer from a PrintFerry printer.")
    p.add_argument("printferry", help="for example http://printferry.local")
    p.add_argument("camera", help="URL that returns one JPEG picture")
    p.add_argument("--key", default=os.environ.get("PRINTFERRY_KEY", ""), help="API key from the Settings page (or set PRINTFERRY_KEY)")
    p.add_argument("--out", default="timelapse", type=Path, help="folder for photos and videos")
    p.add_argument("--every", type=int, default=1, metavar="N", help="one photo every N layers")
    p.add_argument("--seconds", type=float, default=30, help="interval when a file has no layer information")
    p.add_argument("--fps", type=int, default=25)
    p.add_argument("--keep", action="store_true", help="keep the photos after making the video")
    p.add_argument("--poll", type=float, default=2, help=argparse.SUPPRESS)
    p.add_argument("--once", action="store_true", help="stop after one print")
    a = p.parse_args()
    if not a.key:
        p.error("the API key is missing")
    if a.every < 1 or a.fps < 1 or a.seconds <= 0 or a.poll <= 0:
        p.error("numbers must be greater than 0")
    base = a.printferry.rstrip("/")
    if "://" not in base:
        base = "http://" + base

    job, folder, count, last, said, idle, seen, broke = 0, None, 0, None, "", 0, None, False

    def say(text):                               # 同樣的問題只說一次
        nonlocal said
        if text and text != said:
            print(time.strftime("%H:%M:%S"), text, flush=True)
        said = text

    print("Waiting for a print. Press Ctrl+C to quit.", flush=True)
    while True:
        try:
            j = json.loads(get(base + "/api/job", {"X-Api-Key": a.key}, 1 << 20))
            info = j["printferry"]
            now, layer, layers, state = int(info["job"]), int(info["layer"]), int(info["layers"]), info["state"]
            name, done = j["job"]["file"]["name"], float(j["progress"]["completion"])
            size, std = int(j["job"]["file"]["size"]), info.get("mode") == "standard"
        except urllib.error.HTTPError as e:
            say("Wrong API key" if e.code == 403 else f"PrintFerry answered {e.code}")
            time.sleep(10)
            continue
        except (OSError, http.client.HTTPException, ValueError, KeyError, TypeError) as e:
            say(f"Can't reach PrintFerry ({e}). The print goes on; trying again")      # 斷線時列印還在繼續，等它回來
            time.sleep(5)
            continue
        printing = state in ("printing", "paused")
        # 板子重開或斷線時是 unknown，不算印完；確定閒置才結束
        idle = idle + 1 if job and state == "idle" else 0
        broke = broke or state == "idle"
        if printing and now and not name:            # 剛接上，還沒認出檔案
            time.sleep(a.poll)
            continue
        # 標準模式的板子重開後編號會換。檔案相同、中間沒有閒置過、進度也沒有倒退，就是同一次列印
        if job and std and printing and now and now != job and not broke and (name, size) == seen[:2] and done >= seen[2]:
            job = now
        if job and printing and now == job:
            seen, broke = (name, size, done), False
        if job and (idle >= 2 or (printing and now and now != job)):
            print(f"Print ended, {count} photos.", flush=True)
            video(folder, a.fps, a.keep)
            job, idle = 0, 0
            if a.once:
                return
        if printing and now and name and (now != job):
            safe = re.sub(r"[^\w.-]+", "_", re.sub(r"\.(gcode|gco|g)$", "", name, flags=re.I))[:60].strip("._") or "print"
            a.out.mkdir(parents=True, exist_ok=True)
            old = sorted(a.out.glob(f"*_{now}"))      # 程式重開過：接著放在同一個資料夾
            folder = old[-1] if old and old[-1].is_dir() else a.out / f"{time.strftime('%Y-%m-%d_%H%M')}_{safe}_{now}"
            folder.mkdir(exist_ok=True)
            count = max([int(f.stem[6:]) for f in folder.glob("frame_*.jpg") if f.stem[6:].isdigit()], default=0)
            job, last, seen, broke = now, None, (name, size, done), False
            print(f"Started: {name}, {layers or 'unknown number of'} layers -> {folder}", flush=True)
        if job and state == "printing" and now == job:
            due = (layer >= 1 and (last is None or layer < last or layer >= last + a.every)) if layers else (last is None or time.monotonic() - last >= a.seconds)
            if due:
                try:
                    data = photo(a.camera)
                    tmp = folder / "photo.part"
                    tmp.write_bytes(data)
                    tmp.replace(folder / f"frame_{count + 1:05d}.jpg")
                    count += 1
                    last = layer if layers else time.monotonic()
                    say("")
                except (OSError, http.client.HTTPException, ValueError) as e:
                    say(f"No photo: {e}")
        time.sleep(a.poll)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(0)
