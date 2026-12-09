"""Headless frame-sync test harness for obs-proxy-generator.

Drives a *portable* OBS copy through obs-websocket (stdlib-only client),
records several clips of random length, and checks with ffprobe that each
proxy has exactly the same frame count / duration as the main recording.

Usage:
  py -I tools/test/obs_harness.py --obs .test/obs33 --runs 5 --variant simple-mkv
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import random
import secrets
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
PORT = 4466

# --------------------------------------------------------------------------
# Minimal websocket client (RFC 6455, text frames only)


class WS:
    def __init__(self, host: str, port: int):
        self.sock = socket.create_connection((host, port), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET / HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Protocol: obswebsocket.json\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("handshake failed")
            resp += chunk
        head, self.buf = resp.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise ConnectionError(head.decode(errors="replace"))

    def _recv_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def send(self, obj) -> None:
        data = json.dumps(obj).encode()
        header = bytearray([0x81])
        n = len(data)
        if n < 126:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header += struct.pack(">H", n)
        else:
            header.append(0x80 | 127)
            header += struct.pack(">Q", n)
        mask = os.urandom(4)
        header += mask
        self.sock.sendall(bytes(header) + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def recv(self):
        while True:
            b1, b2 = self._recv_exact(2)
            op = b1 & 0x0F
            n = b2 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._recv_exact(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._recv_exact(8))[0]
            payload = self._recv_exact(n)
            if op == 0x1:
                return json.loads(payload)
            if op == 0x8:
                raise ConnectionError("server closed")
            # ping/pong/binary ignored


class OBS:
    def __init__(self, password: str):
        self.ws = WS("127.0.0.1", PORT)
        hello = self.ws.recv()
        ident = {"rpcVersion": 1, "eventSubscriptions": 0}
        auth = hello["d"].get("authentication")
        if auth:
            secret = base64.b64encode(hashlib.sha256((password + auth["salt"]).encode()).digest())
            ident["authentication"] = base64.b64encode(
                hashlib.sha256(secret + auth["challenge"].encode()).digest()
            ).decode()
        self.ws.send({"op": 1, "d": ident})
        msg = self.ws.recv()
        assert msg["op"] == 2, msg
        self.n = 0

    def call(self, rtype: str, data: dict | None = None, check: bool = True):
        self.n += 1
        rid = str(self.n)
        self.ws.send({"op": 6, "d": {"requestType": rtype, "requestId": rid, "requestData": data or {}}})
        while True:
            msg = self.ws.recv()
            if msg["op"] == 7 and msg["d"]["requestId"] == rid:
                st = msg["d"]["requestStatus"]
                if check and not st["result"]:
                    raise RuntimeError(f"{rtype} failed: {st}")
                return msg["d"].get("responseData", {})


# --------------------------------------------------------------------------
# Portable OBS configuration

VARIANTS = {
    # name: (output mode, recording format, simple RecQuality)
    "simple-mkv": ("Simple", "mkv", "Small"),
    "simple-hmp4": ("Simple", "hybrid_mp4", "Small"),
    "simple-stream-mkv": ("Simple", "mkv", "Stream"),
    "simple-lossless": ("Simple", "mkv", "Lossless"),  # ffmpeg_output: AVI / Ut Video / PCM
    "adv-mkv": ("Advanced", "mkv", None),
    "adv-hmp4": ("Advanced", "hybrid_mp4", None),
    # advanced "Custom Output (FFmpeg)" (ffmpeg_output)
    "adv-ffmpeg-avi": ("Advanced", "mkv", None),
    "adv-ffmpeg-mkv": ("Advanced", "mkv", None),
    "adv-ffmpeg-url": ("Advanced", "mkv", None),  # needs --url
}

# AdvOut keys of the custom FFmpeg variants
FFMPEG_VARIANTS = {
    "adv-ffmpeg-avi": {"FFFormat": "avi", "FFExtension": "avi", "FFVEncoder": "utvideo",
                       "FFAEncoder": "pcm_s16le"},
    "adv-ffmpeg-mkv": {"FFFormat": "matroska", "FFExtension": "mkv", "FFVEncoder": "libx264",
                       "FFAEncoder": "aac", "FFVBitrate": 8000, "FFABitrate": 192},
    "adv-ffmpeg-url": {"FFFormat": "rtsp", "FFExtension": "", "FFVEncoder": "libx264",
                       "FFAEncoder": "aac", "FFVBitrate": 4000, "FFABitrate": 160},
}


def write_ini(path: Path, sections: dict[str, dict[str, object]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    lines = []
    for sec, kv in sections.items():
        lines.append(f"[{sec}]")
        lines += [f"{k}={v}" for k, v in kv.items()]
        lines.append("")
    # OBS reads ini files as UTF-8 with BOM
    path.write_text("\n".join(lines), encoding="utf-8-sig")


def obs_version(obs_root: Path) -> tuple[int, int, int]:
    """Product version of the portable OBS (e.g. (32, 1, 2))."""
    exe = obs_root / "bin" / "64bit" / "obs64.exe"
    out = subprocess.run(["pwsh", "-NoProfile", "-Command", f"(Get-Item '{exe}').VersionInfo.ProductVersion"],
                         capture_output=True, text=True).stdout.strip()
    parts = [int(x) for x in out.split(".")[:3] if x.isdigit()]
    return tuple((parts + [0, 0, 0])[:3]) if parts else (33, 0, 3)


def output_entry(spec: str) -> dict:
    """"wav" -> preset only; "wav:onefile" -> all tracks in one file (.mka)."""
    preset, _, opt = spec.partition(":")
    entry = {"preset": preset, "name": preset}
    if opt == "onefile":
        entry["audio_split_tracks"] = False
    elif opt == "nvenc-soft":
        entry["video_encoder"] = "obs_nvenc_hevc_soft"
    elif opt == "x264":
        entry["video_encoder"] = "obs_x264"
    elif opt == "nvenc-uhq":  # NVENC HEVC with the UHQ tuning (which forces B-frames in obs-nvenc)
        entry["video_encoder"] = "obs_nvenc_hevc_tex"
        entry["video_settings"] = {"obs_nvenc_hevc_tex": {"tune": "uhq", "rate_control": "CQP", "cqp": 30}}
    elif opt == "mka":  # single file in Matroska audio, e.g. PCM without the 4 GB limit
        entry["format"] = "mka"
        entry["split"] = False
    return entry


def configure(obs_root: Path, rec_dir: Path, variant: str, fps: int, password: str,
              outputs: list[str], main_split: bool = False, rec_tracks: int = 1,
              main_encoder: str = "obs_x264", url: str = "", save_dir: str = "", lang: str = "") -> None:
    mode, fmt, quality = VARIANTS[variant]
    cfg = obs_root / "config" / "obs-studio"
    major, minor, patch = obs_version(obs_root)
    # LastVersion = MAKE_SEMANTIC_VERSION of the running OBS, so no
    # "what's new" / migration prompts appear.
    user = {
        "General": {"FirstRun": "true", "EnableAutoUpdates": "false"},
        "Basic": {"Profile": "Test", "ProfileDir": "Test", "SceneCollection": "Test",
                  "SceneCollectionFile": "Test.json", "ConfigOnNewProfile": "false"},
        "BasicWindow": {"WarnBeforeStartingStream": "false", "WarnBeforeStoppingStream": "false",
                        "WarnBeforeStoppingRecord": "false", "SysTrayEnabled": "false"},
    }
    general = {"EnableAutoUpdates": "false", "InfoIncrement": -1, "Pre33.0Migrated": "true",
               "LastVersion": (major << 24) | (minor << 16) | patch}
    if lang:
        # OBS UI language (global.ini up to 30, user.ini from 31; set in both)
        general["Language"] = lang
        user["General"]["Language"] = lang
    if major < 31:
        # OBS 30 keeps profile / window settings in global.ini (user.ini is 31+)
        general["FirstRun"] = "true"
        write_ini(cfg / "global.ini", {"General": general, "Basic": user["Basic"],
                                       "BasicWindow": user["BasicWindow"]})
    else:
        write_ini(cfg / "global.ini", {"General": general})
    write_ini(cfg / "user.ini", user)
    rec = str(rec_dir).replace("\\", "/")
    adv = {"RecType": "Standard", "RecFilePath": rec, "RecFormat2": fmt,
           "RecEncoder": main_encoder, "Encoder": main_encoder, "RecTracks": rec_tracks,
           # OBS's own automatic splitting (advanced mode); 15 min never triggers in tests
           "RecSplitFile": "true" if main_split else "false", "RecSplitFileType": "Time",
           "RecSplitFileTime": 15}
    if variant in FFMPEG_VARIANTS:
        adv.update({"RecType": "FFmpeg", "FFOutputToFile": "true", "FFFilePath": rec,
                    "FFAudioMixes": rec_tracks, "FFVGOPSize": 120})
        adv.update(FFMPEG_VARIANTS[variant])
        if url:
            adv.update({"FFOutputToFile": "false", "FFURL": url})
    write_ini(
        cfg / "basic" / "profiles" / "Test" / "basic.ini",
        {
            "General": {"Name": "Test"},
            "Video": {"BaseCX": 1920, "BaseCY": 1080, "OutputCX": 1920, "OutputCY": 1080,
                      "FPSType": 0, "FPSCommon": fps},
            "Output": {"Mode": mode},
            "SimpleOutput": {"FilePath": rec, "RecFormat2": fmt, "RecQuality": quality or "Small",
                             "RecTracks": rec_tracks,
                             "RecEncoder": "x264", "StreamEncoder": "x264"},
            "AdvOut": adv,
        },
    )
    ws = cfg / "plugin_config" / "obs-websocket" / "config.json"
    ws.parent.mkdir(parents=True, exist_ok=True)
    ws.write_text(json.dumps({"alerts_enabled": False, "auth_required": True, "first_load": False,
                              "server_enabled": True, "server_password": password,
                              "server_port": PORT}))
    # Plugin outputs: only the preset id; the plugin fills in the preset's values.
    pc = cfg / "plugin_config" / "obs-proxy-generator" / "config.json"
    pc.parent.mkdir(parents=True, exist_ok=True)
    pc.write_text(json.dumps({"version": 1, "enabled": True,
                              "custom_save_dir": bool(save_dir), "save_dir": save_dir,
                              "outputs": [output_entry(o) for o in outputs]}))


def deploy_plugin(obs_root: Path, build_dir: str = "build_x64", layout: str = "legacy") -> None:
    """Copy the DLL + locale files into the portable OBS.
    legacy: obs-plugins/64bit + data/obs-plugins/<name> (all versions)
    new:    plugins/<name>/<name>.dll + plugins/<name>/data (OBS 33+ plugin manager)
    The other layout is removed so the module is never loaded twice."""
    import shutil
    name = "obs-proxy-generator"
    dll = REPO / build_dir / "RelWithDebInfo" / f"{name}.dll"
    legacy_bin = obs_root / "obs-plugins" / "64bit"
    legacy_data = obs_root / "data" / "obs-plugins" / name
    new_root = obs_root / "plugins" / name
    if layout == "new":
        for f in (legacy_bin / f"{name}.dll", legacy_bin / f"{name}.pdb"):
            f.unlink(missing_ok=True)
        shutil.rmtree(legacy_data, ignore_errors=True)
        dst, data_dst = new_root, new_root / "data" / "locale"
    else:
        shutil.rmtree(new_root, ignore_errors=True)
        dst, data_dst = legacy_bin, legacy_data / "locale"
    dst.mkdir(parents=True, exist_ok=True)
    (dst / dll.name).write_bytes(dll.read_bytes())
    pdb = dll.with_suffix(".pdb")
    if pdb.exists():
        (dst / pdb.name).write_bytes(pdb.read_bytes())
    data_dst.mkdir(parents=True, exist_ok=True)
    for f in (REPO / "data" / "locale").glob("*.ini"):
        (data_dst / f.name).write_bytes(f.read_bytes())


BITS = 16


def make_media(path: Path, fps: int) -> None:
    """Test pattern whose frame index is drawn as 16 vertical black/white
    stripes (LSB on the left), readable even after downscaling."""
    if path.exists():
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    src = (f"color=c=gray:s={BITS}x1:r={fps}:d=30,format=gray,"
           f"geq=lum='255*mod(floor(N/pow(2\\,X))\\,2)',"
           f"scale=1920:1080:flags=neighbor,format=yuv420p")
    subprocess.run(
        ["ffmpeg", "-v", "error", "-y",
         "-f", "lavfi", "-i", src,
         "-f", "lavfi", "-i", "sine=frequency=1000:beep_factor=4:duration=30",
         "-c:v", "libx264", "-preset", "veryfast", "-crf", "18", "-pix_fmt", "yuv420p",
         "-c:a", "aac", "-shortest", str(path)],
        check=True,
    )


# --------------------------------------------------------------------------
# Verification


def probe(path: str) -> dict:
    out = subprocess.run(
        # count stored packets, not decodable frames: OBS's own file may hold a
        # trailing B-frame whose reference was cut off.
        ["ffprobe", "-v", "error", "-count_packets", "-show_entries",
         "stream=codec_type,nb_read_packets,duration,start_time,width,height:stream_tags=DURATION"
         ":format=duration",
         "-of", "json", path],
        capture_output=True, text=True, check=True,
    ).stdout
    j = json.loads(out)
    v = next(s for s in j["streams"] if s["codec_type"] == "video")
    a = next((s for s in j["streams"] if s["codec_type"] == "audio"), None)
    return {
        "frames": int(v.get("nb_read_packets", -1)),
        "v_dur": parse_dur(v),
        "v_start": float(v.get("start_time") or "nan"),
        "a_dur": parse_dur(a) if a else None,
        "fmt_dur": float(j["format"].get("duration") or "nan"),
        "size": f'{v.get("width")}x{v.get("height")}',
    }


def frame_code(path: str, idx: int) -> int:
    """Decode the stripe-encoded source frame number shown in frame `idx`."""
    raw = subprocess.run(
        ["ffmpeg", "-v", "error", "-i", path, "-vf",
         f"select=eq(n\\,{idx}),scale={BITS}:1:flags=area,format=gray",
         "-frames:v", "1", "-f", "rawvideo", "-"],
        capture_output=True, check=True,
    ).stdout
    if len(raw) < BITS:
        return -1
    return sum((1 << i) for i in range(BITS) if raw[i] >= 128)


def parse_dur(s: dict) -> float:
    if s.get("duration"):
        return float(s["duration"])
    tag = (s.get("tags") or {}).get("DURATION")
    if tag:
        h, m, sec = tag.split(":")
        return int(h) * 3600 + int(m) * 60 + float(sec)
    return float("nan")


AUDIO_ONLY = {"wav": ".wav", "flac": ".flac"}
SUFFIX = {"proxy": "_Proxy", "540": "_540", "720": "_720", "2k": "_1080_2K"}


def audio_paths_for(main: str, preset: str, rec_tracks: int) -> list[tuple[int, str]]:
    """(audio stream index in the main file, path): WAV/FLAC write one file per
    track when there are several (<stem>_Track<n>)."""
    p = Path(main)
    ext = AUDIO_ONLY[preset]
    tracks = [i for i in range(6) if rec_tracks & (1 << i)] or [0]
    if len(tracks) == 1:
        return [(0, str(p.parent / f"{p.stem}{ext}"))]
    return [(k, str(p.parent / f"{p.stem}_Track{t + 1}{ext}")) for k, t in enumerate(tracks)]


def output_path_for(main: str, preset: str) -> str:
    p = Path(main)
    sub = p.parent / "Proxies" if preset == "proxy" else p.parent
    # "same as recording" for an AVI (Lossless / FFmpeg) recording is Matroska
    ext = ".mkv" if p.suffix.lower() == ".avi" else p.suffix
    return str(sub / f"{p.stem}{SUFFIX[preset]}{ext}")


def pcm_head(path: str, stream: int, seconds: float) -> bytes:
    """First `seconds` of an audio track as raw s16le stereo."""
    return subprocess.run(
        ["ffmpeg", "-v", "error", "-i", path, "-map", f"0:a:{stream}", "-t", str(seconds),
         "-f", "s16le", "-ac", "2", "-"],
        capture_output=True, check=True,
    ).stdout


def audio_offset(main: str, out: str, stream: int = 0, search: int = 4800) -> int | None:
    """Start of `out` relative to `main` in samples (positive: out starts later
    in the signal), found by matching 100 ms of main sample-exactly; None if
    there is no exact match within +-search samples."""
    import array
    a = array.array("h", pcm_head(main, stream, 0.5))
    b = array.array("h", pcm_head(out, 0, 0.5))
    n, s0 = 4800, search
    if len(a) < 2 * (s0 + n) or len(b) < 2 * (2 * s0 + n):
        return None
    ref = a[2 * s0: 2 * (s0 + n)]
    for off in range(-s0, s0 + 1):
        st = 2 * (s0 + off)
        if b[st: st + 2 * n] == ref:
            return -off
    return None


def audio_end(path: str, stream: int = 0) -> float:
    """End of an audio track's decoded timeline (last pts + duration).
    Unlike the DURATION tag this excludes the encoder priming."""
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", f"a:{stream}", "-show_entries",
         "packet=pts_time,duration_time", "-of", "csv=p=0", path],
        capture_output=True, text=True, check=True,
    ).stdout
    end = float("nan")
    for line in out.splitlines():
        parts = line.strip().strip(",").split(",")
        if len(parts) >= 2 and parts[0] not in ("", "N/A") and parts[1] not in ("", "N/A"):
            e = float(parts[0]) + float(parts[1])
            end = e if end != end else max(end, e)
    return end


def probe_audio(path: str) -> dict:
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
         "stream=duration,codec_name:stream_tags=DURATION:format=duration", "-of", "json", path],
        capture_output=True, text=True, check=True,
    ).stdout
    j = json.loads(out)
    st = j["streams"][0]
    d = parse_dur(st)
    if d != d:  # nan
        d = float(j["format"].get("duration") or "nan")
    return {"a_dur": d, "codec": st.get("codec_name")}


def wait_file_stable(path: str, timeout: float = 30) -> bool:
    end = time.time() + timeout
    last = -1
    while time.time() < end:
        if os.path.exists(path):
            size = os.path.getsize(path)
            if size == last and size > 0:
                try:
                    probe(path)
                    return True
                except Exception:
                    pass
            last = size
        time.sleep(0.5)
    return False


def wait_file_stable_audio(path: str, timeout: float = 30) -> bool:
    end = time.time() + timeout
    last = -1
    while time.time() < end:
        if os.path.exists(path):
            size = os.path.getsize(path)
            if size == last and size > 0:
                try:
                    probe_audio(path)
                    return True
                except Exception:
                    pass
            last = size
        time.sleep(0.5)
    return False


def ui_shot(exe: Path, png: str, row: int, scroll: int = 0) -> int:
    """Start OBS with the settings dialog open and screenshot that window."""
    env = dict(os.environ, OBS_PROXY_GENERATOR_OPEN_SETTINGS=str(row), OBS_PROXY_GENERATOR_SCROLL=str(scroll))
    proc = subprocess.Popen(
        [str(exe), "--portable", "--multi", "--disable-shutdown-check", "--disable-updater",
         "--disable-missing-files-check"],
        cwd=exe.parent, env=env,
    )
    try:
        time.sleep(15)
        script = r"""
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System; using System.Text; using System.Collections.Generic; using System.Runtime.InteropServices;
public static class W {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  public struct RECT { public int L, T, R, B; }
  public static List<IntPtr> Find(uint want) {
    var res = new List<IntPtr>();
    EnumWindows((h, l) => { uint pid; GetWindowThreadProcessId(h, out pid);
      if (pid == want && IsWindowVisible(h)) res.Add(h); return true; }, IntPtr.Zero);
    return res;
  }
}
'@
[W]::SetProcessDPIAware() | Out-Null
$target = $null
foreach ($h in [W]::Find(%d)) {
  $sb = New-Object System.Text.StringBuilder 256
  [W]::GetWindowText($h, $sb, 256) | Out-Null
  $t = $sb.ToString()
  Write-Output "window: '$t'"
  if ($t -like '*Video Proxy Generator*' -or $t -like 'Settings.*') { $target = $h }
}
if (-not $target) { Write-Output 'dialog not found'; exit 1 }
# Render only the dialog itself (PW_RENDERFULLCONTENT): never copy the screen,
# which could capture other windows the user has open.
$r = New-Object W+RECT
[W]::GetWindowRect($target, [ref]$r) | Out-Null
$bmp = New-Object System.Drawing.Bitmap ($r.R - $r.L), ($r.B - $r.T)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
[W]::PrintWindow($target, $hdc, 2) | Out-Null
$g.ReleaseHdc($hdc)
$bmp.Save('%s')
Write-Output "saved $($bmp.Width)x$($bmp.Height)"
""" % (proc.pid, png.replace("'", "''"))
        out = subprocess.run(["pwsh", "-NoProfile", "-Command", script], capture_output=True, text=True,
                             encoding="cp932", errors="replace")
        print(out.stdout.strip(), out.stderr.strip())
        return out.returncode
    finally:
        subprocess.run(["pwsh", "-NoProfile", "-Command",
                        f"(Get-Process -Id {proc.pid}).CloseMainWindow() | Out-Null"], check=False)
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()


# --------------------------------------------------------------------------


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--obs", default=str(REPO / ".test" / "obs33"))
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--variant", default="simple-mkv", choices=sorted(VARIANTS))
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--min", type=float, default=2.0)
    ap.add_argument("--max", type=float, default=8.0)
    ap.add_argument("--codes", action="store_true",
                    help="also decode the source frame number of first/last frames")
    ap.add_argument("--ui-shot", metavar="PNG",
                    help="only open the settings dialog (row --ui-row) and save a screenshot")
    ap.add_argument("--ui-row", type=int, default=0)
    ap.add_argument("--ui-scroll", type=int, default=0, help="scroll the editor to this position")
    ap.add_argument("--layout", default="legacy", choices=["legacy", "new"],
                    help="plugin folder layout: legacy (all versions) or new (OBS 33+ plugins/<name>/)")
    ap.add_argument("--build-dir", default="build_x64",
                    help="build folder of the DLL to test (build_x64_obs30 for the OBS 30 build)")
    ap.add_argument("--main-encoder", default="obs_x264",
                    help="advanced-mode recording encoder id (e.g. obs_nvenc_hevc_tex)")
    ap.add_argument("--rec-tracks", type=int, default=1, help="recording audio tracks (bitmask)")
    ap.add_argument("--main-split", action="store_true",
                    help="enable OBS's automatic file splitting (advanced mode)")
    ap.add_argument("--url", default="", help="custom FFmpeg output URL (adv-ffmpeg-url)")
    ap.add_argument("--save-dir", default="", help="plugin save folder (custom_save_dir)")
    ap.add_argument("--lang", default="", help="OBS UI language (e.g. zh-CN, zh-TW, ko-KR, en-US, de-DE)")
    ap.add_argument("--fail-encoder", default="",
                    help="preset id whose video encoder is made to fail initializing (test hook); "
                         "its file must not appear, the others and the recording must be intact")
    ap.add_argument("--outputs", default="proxy",
                    help="comma-separated presets to configure (proxy,540,720,wav,flac)")
    args = ap.parse_args()

    obs_root = Path(args.obs).resolve()
    work = REPO / ".test" / "work"
    rec_dir = work / "rec" / args.variant
    rec_dir.mkdir(parents=True, exist_ok=True)
    media = work / f"framecode_{args.fps}.mp4"
    make_media(media, args.fps)

    password = secrets.token_urlsafe(18)
    outputs = [o.strip() for o in args.outputs.split(",") if o.strip()]
    configure(obs_root, rec_dir, args.variant, args.fps, password, outputs, args.main_split, args.rec_tracks,
              args.main_encoder, args.url, args.save_dir.replace("\\", "/"), args.lang)
    deploy_plugin(obs_root, args.build_dir, args.layout)

    exe = obs_root / "bin" / "64bit" / "obs64.exe"
    if args.ui_shot:
        return ui_shot(exe, args.ui_shot, args.ui_row, args.ui_scroll)
    env = dict(os.environ)
    if args.fail_encoder:
        env["OBS_PROXY_GENERATOR_TEST_FAIL_ENCODER"] = args.fail_encoder
    proc = subprocess.Popen(
        [str(exe), "--portable", "--multi", "--disable-shutdown-check", "--disable-updater",
         "--disable-missing-files-check"],
        cwd=exe.parent, env=env,
    )
    results = []
    try:
        obs = None
        for _ in range(60):
            try:
                obs = OBS(password)
                break
            except OSError:
                time.sleep(1)
        if not obs:
            print("could not connect to obs-websocket")
            return 2
        for _ in range(60):
            try:
                obs.call("GetVersion")
                obs.call("GetInputList")
                break
            except RuntimeError:
                time.sleep(1)

        # Strip global audio devices (do not capture the host's real audio),
        # add the test pattern.
        for inp in obs.call("GetInputList")["inputs"]:
            if inp["inputKind"].startswith("wasapi"):
                obs.call("RemoveInput", {"inputName": inp["inputName"]}, check=False)
        scene = obs.call("GetCurrentProgramScene")["currentProgramSceneName"]
        names = {i["inputName"] for i in obs.call("GetInputList")["inputs"]}
        media_settings = {"local_file": str(media), "looping": True, "is_local_file": True}
        if "Test Pattern" not in names:
            obs.call("CreateInput", {"sceneName": scene, "inputName": "Test Pattern",
                                     "inputKind": "ffmpeg_source", "inputSettings": media_settings,
                                     "sceneItemEnabled": True})
        else:
            obs.call("SetInputSettings", {"inputName": "Test Pattern", "inputSettings": media_settings})
        time.sleep(3)

        raw_main = args.variant == "simple-lossless" or args.variant in FFMPEG_VARIANTS
        # sample-exact comparison needs the recording's audio to be PCM
        pcm_main = raw_main and FFMPEG_VARIANTS.get(args.variant, {}).get("FFAEncoder", "pcm_s16le") == "pcm_s16le"
        rng = random.Random()
        for i in range(args.runs):
            dur = rng.uniform(args.min, args.max)
            t_start = time.time()
            obs.call("StartRecord")
            time.sleep(dur)
            main_path = obs.call("StopRecord")["outputPath"]
            if args.url:
                # recording went to the URL: list what we wrote and check it is sane
                for _ in range(120):
                    if not obs.call("GetRecordStatus")["outputActive"]:
                        break
                    time.sleep(0.25)
                time.sleep(4)
                base = Path(args.save_dir) if args.save_dir else rec_dir
                files = [f for f in base.rglob("*") if f.is_file() and f.stat().st_mtime >= t_start]
                if not files:
                    print(f"[{i}] no output files in {base}")
                    results.append(False)
                for f in sorted(files):
                    if f.suffix in (".wav", ".flac"):
                        a = probe_audio(str(f))
                        ok = abs(a["a_dur"] - dur) < 1.0
                        print(f"[{i}] {f.relative_to(base)} audio {a['a_dur']:.3f}s (clip {dur:.2f}s) "
                              f"-> {'OK' if ok else 'BAD'}", flush=True)
                    else:
                        p = probe(str(f))
                        ok = abs(p["frames"] / args.fps - dur) < 1.0
                        print(f"[{i}] {f.relative_to(base)} {p['frames']}f {p['v_dur']:.3f}s a={p['a_dur']} "
                              f"(clip {dur:.2f}s) -> {'OK' if ok else 'BAD'}", flush=True)
                    results.append(ok)
                time.sleep(1)
                continue
            for _ in range(120):
                if not obs.call("GetRecordStatus")["outputActive"]:
                    break
                time.sleep(0.25)
            if not wait_file_stable(main_path):
                print(f"[{i}] main file unfinished: {main_path}")
                results.append(False)
                continue
            m = probe(main_path)
            if args.fail_encoder:
                # the recording itself must not be held back by the failed output
                ok = m["frames"] > 0 and abs(m["frames"] / args.fps - dur) < 1.0
                print(f"[{i}] recording {m['frames']}f for a {dur:.2f}s clip -> {'OK' if ok else 'BROKEN'}",
                      flush=True)
                results.append(ok)
            if m["a_dur"] is not None and (raw_main or m["a_dur"] != m["a_dur"]):
                # AVI has no audio duration field, and ffmpeg_output's AAC
                # duration tag counts the encoder priming: use the end of the
                # last packet
                m["a_dur"] = audio_end(main_path, 0)
            for spec in outputs:
                preset, _, opt = spec.partition(":")
                if preset in AUDIO_ONLY and opt in ("onefile", "mka"):
                    # all tracks in one Matroska audio file
                    path = str(Path(main_path).with_suffix(".mka"))
                    ntracks = max(1, bin(args.rec_tracks & 63).count("1"))
                    if ntracks == 1 and opt == "onefile":
                        path = str(Path(main_path).with_suffix(AUDIO_ONLY[preset]))
                    if not wait_file_stable_audio(path):
                        print(f"[{i}] {spec}: missing/unfinished {path}")
                        results.append(False)
                        continue
                    for stream in range(ntracks):
                        a_end = audio_end(path, stream)
                        m_end = audio_end(main_path, stream)
                        diff_ms = (a_end - m_end) * 1000
                        same = abs(diff_ms) < (1.5 if preset == "wav" else 60.0)
                        print(f"[{i}] {spec} track {stream + 1}: main audio end={m_end:.4f} out={a_end:.4f} "
                              f"(diff {diff_ms:+.2f}ms) -> {'OK' if same else 'MISMATCH'}", flush=True)
                        results.append(same)
                    continue
                if preset in AUDIO_ONLY:
                    for stream, path in audio_paths_for(main_path, preset, args.rec_tracks):
                        ok = wait_file_stable_audio(path)
                        if not ok:
                            print(f"[{i}] {preset}: missing/unfinished {path}")
                            results.append(False)
                            continue
                        a = probe_audio(path)
                        m_end = audio_end(main_path, stream)
                        if pcm_main and preset == "wav":
                            off = audio_offset(main_path, path, stream)
                            print(f"[{i}] {preset} start offset vs recording: "
                                  f"{'no exact match' if off is None else f'{off} samples'}", flush=True)
                            results.append(off == 0)
                        diff_ms = (a["a_dur"] - m_end) * 1000
                        # WAV is cut to the exact sample (MKV timestamps are in ms);
                        # FLAC only at its (larger) frames
                        tol = 1.5 if preset == "wav" else 60.0
                        same = abs(diff_ms) < tol
                        print(f"[{i}] {preset:5s} {dur:5.2f}s {Path(path).name[-14:]} main audio end={m_end:.4f} "
                              f"{preset}={a['a_dur']:.4f} ({a['codec']}, diff {diff_ms:+.2f}ms) -> "
                              f"{'OK' if same else 'MISMATCH'}", flush=True)
                        results.append(same)
                    continue
                path = output_path_for(main_path, preset)
                if preset == args.fail_encoder:
                    # its encoder never initializes: dropped, no file
                    time.sleep(1)
                    gone = not Path(path).exists()
                    print(f"[{i}] {preset}: encoder made to fail -> "
                          f"{'no file (OK)' if gone else 'UNEXPECTED FILE ' + path}", flush=True)
                    results.append(gone)
                    continue
                if not wait_file_stable(path):
                    print(f"[{i}] {preset}: missing/unfinished {path}")
                    results.append(False)
                    continue
                p = probe(path)
                # raw recordings: our AAC starts at the nearest packet to the
                # recording's PCM start, so allow half a packet
                a_tol = 0.012 if raw_main else 0.001
                same = (m["frames"] == p["frames"] and abs(m["v_dur"] - p["v_dur"]) < 0.5 / args.fps
                        and (m["a_dur"] is None or abs(m["a_dur"] - p["a_dur"]) < a_tol))
                line = (f"[{i}] {preset:5s} {dur:5.2f}s main={m['frames']}f/{m['v_dur']:.4f}s "
                        f"out={p['frames']}f/{p['v_dur']:.4f}s ({p['size']}) "
                        f"a_dur main={m['a_dur']:.4f} out={p['a_dur']:.4f} -> {'OK' if same else 'MISMATCH'}")
                if args.codes and m["frames"] > 2:
                    mf, ml = frame_code(main_path, 0), frame_code(main_path, m["frames"] - 1)
                    pf, pl = frame_code(path, 0), frame_code(path, p["frames"] - 1)
                    # The output holds consecutive frames; when the main recording
                    # has a B-frame hole at its tail, the output's last timestamps
                    # are remapped to match, so only its *content* may lag by the
                    # size of that hole.
                    period = 30 * args.fps  # test pattern loops every 30 s
                    # (a loop restart of the media source may repeat a frame, so
                    # only judge the tail when the clip did not wrap)
                    wrapped = pf + p["frames"] - 1 >= period
                    aligned = mf >= 0 and mf == pf and (wrapped or pl == pf + p["frames"] - 1)
                    tail_lag = (ml - pl) % period
                    same = same and aligned
                    line += (f" | src-frame first main={mf} out={pf}, last main={ml} out={pl} "
                             f"(tail lag {tail_lag}) {'aligned' if aligned else 'SHIFTED'}")
                print(line, flush=True)
                results.append(same)
            time.sleep(1)
    finally:
        # Close OBS gracefully (WM_CLOSE) so logs/configs are flushed.
        subprocess.run(["pwsh", "-NoProfile", "-Command",
                        f"(Get-Process -Id {proc.pid}).CloseMainWindow() | Out-Null"], check=False)
        try:
            proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            proc.kill()

    passed = sum(results)
    print(f"{args.variant}: {passed}/{len(results)} runs matched")
    return 0 if results and passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
