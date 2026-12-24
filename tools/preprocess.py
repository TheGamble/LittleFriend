#!/usr/bin/env python3
"""
LittleFriend Offline Media Preprocessor
---------------------------------------
Walks a Sonarr-organized TV directory, transcodes episodes once on your PC
into native pre-rotated active-picture H.264 + 2-pass loudness-normalized mono
AAC, extracts optional upright landscape thumbnails, and writes a FAT32-safe
library.json manifest for instant loading on the Pi Zero 2 W.

Example source layout:
  ./TV/Friends (1994)/Season 01/
      Friends (1994) - S01E03 - The One with the Thumb -TENEIGHTY.mkv

Output layout:
  ./out/Friends (1994)/Season 01/
      Friends - S01E03 - The One with the Thumb - LF.mp4
      Friends - S01E03 - The One with the Thumb - LF.jpg   (if --thumbs enabled)
  ./out/library.json
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from fractions import Fraction
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any

VIDEO_EXTENSIONS = {".mkv", ".mp4", ".avi", ".mov", ".m4v", ".wmv", ".ts", ".webm"}

# Sonarr standard naming:
# "Show Name - S01E05 - Episode Title [WEBDL-1080p][EAC3 5.1][x265].mkv"
# Also handles multi-episode ("S01E01-E02" / "S01E01E02") and missing titles.
SONARR_RE = re.compile(
    r"^(?P<show>.+?)\s*-\s*"
    r"[Ss](?P<season>\d{1,3})[Ee](?P<ep>\d{1,3})"
    r"(?:[-–]?[Ee](?P<ep_end>\d{1,3}))?"
    r"(?:\s*-\s*(?P<rest>.*))?$"
)
SEASON_DIR_RE = re.compile(r"^(?:Season|Specials|S)\s*(\d+)?$", re.IGNORECASE)
YEAR_SUFFIX_RE = re.compile(r"\s*\(\d{4}\)$")
BRACKET_TAG_RE = re.compile(r"\[[^\]]*\]")
RELEASE_GROUP_RE = re.compile(r"\s+-[A-Za-z0-9._]{2,}$")
MULTI_SPACE_RE = re.compile(r"\s{2,}")

# Characters forbidden on FAT32 (vfat) filesystems
FAT32_BAD_CHARS_RE = re.compile(r'[<>:"/\\|?*\x00-\x1f]')


@dataclass
class EpisodeJob:
    src: Path
    out_video: Path
    out_thumb: Path
    rel_video: str
    rel_thumb: str
    show_key: str
    show_title: str
    season: int
    episode: int
    episode_end: int | None
    title: str
    src_size: int
    src_mtime: float


def sanitize_fat32(name: str, max_len: int = 120) -> str:
    """Make a filename or folder name safe for FAT32 (/video)."""
    cleaned = FAT32_BAD_CHARS_RE.sub("", name)
    cleaned = MULTI_SPACE_RE.sub(" ", cleaned).strip(" .")
    if not cleaned:
        cleaned = "Untitled"
    if len(cleaned) > max_len:
        cleaned = cleaned[:max_len].rstrip(" .")
    return cleaned


def clean_series_name(show_folder: str) -> str:
    """Strip trailing '(YYYY)' for filenames while keeping the folder name intact."""
    return MULTI_SPACE_RE.sub(" ", YEAR_SUFFIX_RE.sub("", show_folder)).strip(" .")


def parse_fraction(value: str | None) -> float:
    if not value or value in ("0/0", "0:0", "N/A"):
        return 0.0
    try:
        if ":" in value:
            num, den = value.split(":", 1)
            f = float(num) / float(den)
        else:
            f = float(Fraction(value))
        return f if f > 0 else 0.0
    except Exception:
        return 0.0


def parse_episode_info(src: Path, input_root: Path) -> tuple[str, int, int, int | None, str]:
    """Extract (show_folder, season, episode, episode_end, episode_title)."""
    rel_parts = src.relative_to(input_root).parts

    # Handles both input_root=./TV and input_root=./TV/<Show>
    if len(rel_parts) >= 2 and not SEASON_DIR_RE.match(rel_parts[0].strip()):
        show_folder = rel_parts[0]
    else:
        show_folder = input_root.name

    season_from_dir: int | None = None
    if len(rel_parts) >= 2:
        parent_name = rel_parts[-2].strip()
        m_dir = SEASON_DIR_RE.match(parent_name)
        if m_dir:
            if parent_name.lower() == "specials":
                season_from_dir = 0
            elif m_dir.group(1) is not None:
                season_from_dir = int(m_dir.group(1))

    stem = src.stem
    m = SONARR_RE.match(stem)
    if m:
        season = int(m.group("season"))
        ep = int(m.group("ep"))
        ep_end = int(m.group("ep_end")) if m.group("ep_end") else None
        raw_rest = m.group("rest") or ""
        clean_title = BRACKET_TAG_RE.sub("", raw_rest)
        clean_title = RELEASE_GROUP_RE.sub("", clean_title.strip())
        clean_title = MULTI_SPACE_RE.sub(" ", clean_title).strip(" -.")
        if not clean_title:
            clean_title = f"Episode {ep:02d}"
        return show_folder, season, ep, ep_end, clean_title

    # Fallback if a file doesn't strictly follow Sonarr naming
    clean_title = BRACKET_TAG_RE.sub("", stem)
    clean_title = RELEASE_GROUP_RE.sub("", clean_title.strip())
    clean_title = MULTI_SPACE_RE.sub(" ", clean_title).strip(" -.")
    m_se = re.search(r"[Ss](\d{1,3})[Ee](\d{1,3})", stem)
    if m_se:
        return show_folder, int(m_se.group(1)), int(m_se.group(2)), None, clean_title
    return show_folder, season_from_dir if season_from_dir is not None else 1, 0, None, clean_title


def discover_jobs(
    input_root: Path,
    output_root: Path,
    only_show: str | None = None,
) -> list[EpisodeJob]:
    jobs: list[EpisodeJob] = []

    for src in sorted(input_root.rglob("*")):
        if not src.is_file() or src.suffix.lower() not in VIDEO_EXTENSIONS:
            continue
        if src.name.startswith("."):
            continue

        show_folder, season, ep, ep_end, title = parse_episode_info(src, input_root)
        if only_show and only_show.lower() not in show_folder.lower():
            continue

        safe_show_dir = sanitize_fat32(show_folder, max_len=80)
        series_name = clean_series_name(show_folder)
        safe_series = sanitize_fat32(series_name, max_len=60)
        safe_season = f"Season {season:02d}"
        ep_code = (
            f"S{season:02d}E{ep:02d}"
            if ep_end is None
            else f"S{season:02d}E{ep:02d}-E{ep_end:02d}"
        )
        safe_title = sanitize_fat32(title, max_len=80)
        if title != f"Episode {ep:02d}":
            out_stem = f"{safe_series} - {ep_code} - {safe_title} - LF"
        else:
            out_stem = f"{safe_series} - {ep_code} - LF"

        out_dir = output_root / safe_show_dir / safe_season
        out_video = out_dir / f"{out_stem}.mp4"
        out_thumb = out_dir / f"{out_stem}.jpg"

        st = src.stat()
        jobs.append(
            EpisodeJob(
                src=src,
                out_video=out_video,
                out_thumb=out_thumb,
                rel_video=out_video.relative_to(output_root).as_posix(),
                rel_thumb=out_thumb.relative_to(output_root).as_posix(),
                show_key=safe_show_dir,
                show_title=series_name,
                season=season,
                episode=ep,
                episode_end=ep_end,
                title=title,
                src_size=st.st_size,
                src_mtime=st.st_mtime,
            )
        )

    return jobs


def probe_media(src: Path) -> dict[str, Any]:
    cmd = [
        "ffprobe",
        "-v",
        "error",
        "-print_format",
        "json",
        "-show_format",
        "-show_streams",
        str(src),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True, check=True)
    return json.loads(res.stdout)


def pick_audio_stream(streams: list[dict[str, Any]]) -> dict[str, Any] | None:
    """Pick best non-commentary audio stream: English -> default -> most channels."""
    audio_streams = [s for s in streams if s.get("codec_type") == "audio"]
    if not audio_streams:
        return None

    def score(s: dict[str, Any]) -> tuple[int, int, int, int]:
        tags = s.get("tags") or {}
        disp = s.get("disposition") or {}
        lang = str(tags.get("language", "")).lower()
        title = str(tags.get("title", "")).lower()

        is_commentary = (
            disp.get("comment", 0) == 1
            or "commentary" in title
            or "director" in title
            or "description" in title
        )
        is_english = lang in ("eng", "en", "english")
        is_default = disp.get("default", 0) == 1
        channels = int(s.get("channels") or 0)

        return (
            0 if is_commentary else 1,
            1 if is_english else 0,
            1 if is_default else 0,
            channels,
        )

    return max(audio_streams, key=score)


def get_source_video_info(streams: list[dict[str, Any]]) -> dict[str, Any]:
    v_streams = [s for s in streams if s.get("codec_type") == "video"]
    real_v = [
        s for s in v_streams if (s.get("disposition") or {}).get("attached_pic", 0) != 1
    ]
    if not real_v:
        raise RuntimeError("No playable video stream found")

    v = real_v[0]
    raw_w = int(v["width"])
    raw_h = int(v["height"])

    # Normalize anamorphic / non-square pixels (e.g., DVD rips)
    sar = parse_fraction(v.get("sample_aspect_ratio"))
    if sar <= 0:
        sar = 1.0

    # Account for existing rotation tags (FFmpeg auto-rotates on decode)
    rot = 0
    tags = v.get("tags") or {}
    if "rotate" in tags:
        try:
            rot = int(round(float(tags["rotate"]))) % 360
        except Exception:
            rot = 0
    for sd in v.get("side_data_list") or []:
        if "rotation" in sd:
            try:
                rot = int(round(float(sd["rotation"]))) % 360
            except Exception:
                pass

    disp_w = raw_w * sar
    disp_h = float(raw_h)
    if rot in (90, 270):
        disp_w, disp_h = disp_h, disp_w

    fps = parse_fraction(v.get("avg_frame_rate"))
    if fps <= 0 or fps > 120:
        fps = parse_fraction(v.get("r_frame_rate"))
    if fps <= 0 or fps > 120:
        fps = 23.976

    return {
        "index": v["index"],
        "disp_w": disp_w,
        "disp_h": disp_h,
        "fps": fps,
        "codec": v.get("codec_name", "unknown"),
    }


def compute_fit_even(
    disp_w: float, disp_h: float, max_w: int = 640, max_h: int = 480
) -> tuple[int, int]:
    """Fit active picture inside max_w x max_h landscape box, mod-2 even dimensions."""
    scale = min(max_w / disp_w, max_h / disp_h)
    w = int(round((disp_w * scale) / 2.0)) * 2
    h = int(round((disp_h * scale) / 2.0)) * 2
    w = max(2, min(max_w, w))
    h = max(2, min(max_h, h))
    w -= w % 2
    h -= h % 2
    return w, h


def build_base_audio_filter(channels: int) -> str:
    """Balanced mono downmix + sub-100Hz trim + gentle soft-knee compression."""
    filters: list[str] = []

    if channels == 6:
        # Balanced 5.1 / 5.1(side): gentle center presence, LFE dropped (sum = 1.00)
        filters.append("pan=mono|c0=0.27*c0+0.27*c1+0.30*c2+0.08*c4+0.08*c5")
    elif channels == 8:
        filters.append(
            "pan=mono|c0=0.23*c0+0.23*c1+0.30*c2+0.06*c4+0.06*c5+0.06*c6+0.06*c7"
        )
    elif channels == 5:
        filters.append("pan=mono|c0=0.27*c0+0.27*c1+0.30*c2+0.08*c3+0.08*c4")
    elif channels == 2:
        filters.append("pan=mono|c0=0.50*c0+0.50*c1")
    elif channels != 1:
        filters.append("aresample=ochl=mono")

    # Strip sub-100Hz rumble tiny speakers can't play + gently tame loud peaks
    filters.append("highpass=f=100")
    filters.append("acompressor=threshold=-18dB:ratio=2.5:attack=15:release=200:knee=6")
    return ",".join(filters)


def measure_loudnorm(src: Path, audio_idx: int, base_af: str) -> dict[str, str] | None:
    """Fast audio-only Pass 1 (-vn) for true linear 2-pass loudnorm."""
    cmd = [
        "ffmpeg",
        "-nostdin",
        "-hide_banner",
        "-nostats",
        "-loglevel",
        "info",
        "-vn",
        "-i",
        str(src),
        "-map",
        f"0:{audio_idx}",
        "-af",
        f"{base_af},loudnorm=I=-20:TP=-2.0:LRA=18:print_format=json",
        "-f",
        "null",
        "-",
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    m = re.search(r'\{[^{}]*"input_i"[^{}]*\}', res.stderr or "", re.DOTALL)
    if not m:
        return None
    try:
        stats = json.loads(m.group(0))
        keys = ("input_i", "input_lra", "input_tp", "input_thresh", "target_offset")
        if any("inf" in str(stats.get(k, "inf")).lower() for k in keys):
            return None
        return {k: str(stats[k]) for k in keys}
    except Exception:
        return None


def build_video_filter(
    land_w: int, land_h: int, fps: float, rotate: str
) -> tuple[str, int, int]:
    """Return (vf_string, stored_w, stored_h)."""
    vf: list[str] = [f"scale={land_w}:{land_h}:flags=lanczos", "setsar=1"]
    if fps > 30.5:
        vf.append("fps=30")

    stored_w, stored_h = land_w, land_h
    if rotate == "left":
        # 90 deg CCW (matches xrandr -o left / video-rotate=270)
        vf.append("transpose=2")
        stored_w, stored_h = land_h, land_w
    elif rotate == "right":
        # 90 deg CW
        vf.append("transpose=1")
        stored_w, stored_h = land_h, land_w
    elif rotate == "180":
        vf.append("hflip,vflip")

    # Force 8-bit yuv420p (required for 10-bit x265 sources)
    vf.append("format=yuv420p")
    return ",".join(vf), stored_w, stored_h


def extract_thumbnail(
    src: Path, out_thumb: Path, duration: float, video_idx: int, thumb_w: int = 160
) -> bool:
    """Extract an upright landscape JPEG thumbnail, skipping intros/fades."""
    seek_sec = min(180.0, max(5.0, duration * 0.15)) if duration > 10 else 0.0
    out_thumb.parent.mkdir(parents=True, exist_ok=True)
    tmp_thumb = out_thumb.with_name(f".{out_thumb.stem}.part.jpg")

    cmd = [
        "ffmpeg",
        "-nostdin",
        "-y",
        "-v",
        "error",
        "-ss",
        f"{seek_sec:.2f}",
        "-i",
        str(src),
        "-map",
        f"0:{video_idx}",
        "-frames:v",
        "1",
        "-vf",
        f"scale={thumb_w}:-2:flags=lanczos",
        "-q:v",
        "5",
        "-f",
        "image2",
        str(tmp_thumb),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode == 0 and tmp_thumb.exists() and tmp_thumb.stat().st_size > 0:
        os.replace(tmp_thumb, out_thumb)
        return True
    tmp_thumb.unlink(missing_ok=True)
    return False


def load_manifest(manifest_path: Path) -> dict[str, Any]:
    if manifest_path.exists():
        try:
            with open(manifest_path, "r", encoding="utf-8") as f:
                return json.load(f)
        except Exception:
            pass
    return {"version": 1, "box": [640, 480], "rotate": "left", "entries": {}}


def save_manifest_atomic(manifest_path: Path, data: dict[str, Any]) -> None:
    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(
        "w", encoding="utf-8", dir=manifest_path.parent, delete=False, suffix=".tmp"
    ) as tf:
        json.dump(data, tf, indent=2, ensure_ascii=False)
        tmp_name = tf.name
    os.replace(tmp_name, manifest_path)


def process_one(
    job: EpisodeJob,
    args: argparse.Namespace,
    existing_entry: dict[str, Any] | None,
) -> tuple[str, EpisodeJob, dict[str, Any] | None, str]:
    # Incremental skip check
    if (
        not args.overwrite
        and job.out_video.exists()
        and job.out_video.stat().st_size > 0
        and existing_entry is not None
        and existing_entry.get("src_size") == job.src_size
        and abs(existing_entry.get("src_mtime", 0) - job.src_mtime) < 1.0
        and existing_entry.get("rotate") == args.rotate
    ):
        if args.thumbs and not job.out_thumb.exists():
            try:
                probe = probe_media(job.src)
                v_info = get_source_video_info(probe.get("streams", []))
                if extract_thumbnail(
                    job.src,
                    job.out_thumb,
                    float(existing_entry.get("duration_sec", 0)),
                    v_info["index"],
                ):
                    existing_entry["thumb"] = job.rel_thumb
            except Exception:
                pass
        return "skipped", job, existing_entry, "up to date"

    try:
        probe = probe_media(job.src)
        streams = probe.get("streams", [])
        fmt = probe.get("format", {})
        duration = float(fmt.get("duration") or 0.0)
        v_info = get_source_video_info(streams)
        a_stream = pick_audio_stream(streams)
    except Exception as e:
        return "error", job, None, f"ffprobe failed: {e}"

    land_w, land_h = compute_fit_even(
        v_info["disp_w"], v_info["disp_h"], args.max_w, args.max_h
    )
    vf_str, stored_w, stored_h = build_video_filter(
        land_w, land_h, v_info["fps"], args.rotate
    )

    if a_stream is not None:
        channels = int(a_stream.get("channels") or 2)
        base_af = build_base_audio_filter(channels)
        af_str = base_af
        if not args.no_loudnorm and not args.dry_run:
            ln = measure_loudnorm(job.src, a_stream["index"], base_af)
            if ln is not None:
                af_str = (
                    f"{base_af},loudnorm=I=-20:TP=-2.0:LRA=18:linear=true:"
                    f"measured_I={ln['input_i']}:measured_LRA={ln['input_lra']}:"
                    f"measured_TP={ln['input_tp']}:measured_thresh={ln['input_thresh']}:"
                    f"offset={ln['target_offset']}"
                )
        a_desc = f"{a_stream.get('codec_name', '?')} {channels}ch -> mono"
    else:
        channels = 0
        af_str = None
        a_desc = "no audio"

    if args.dry_run:
        return (
            "dry_run",
            job,
            None,
            f"{v_info['codec']} {int(round(v_info['disp_w']))}x{int(round(v_info['disp_h']))} "
            f"-> {land_w}x{land_h} (stored {stored_w}x{stored_h}) | {a_desc} | out={job.rel_video}",
        )

    job.out_video.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = job.out_video.with_name(f".{job.out_video.stem}.part.mp4")
    tmp_out.unlink(missing_ok=True)

    cmd = [
        "ffmpeg",
        "-nostdin",
        "-y",
        "-v",
        "error",
        "-i",
        str(job.src),
        "-map",
        f"0:{v_info['index']}",
    ]
    if a_stream is not None:
        cmd += ["-map", f"0:{a_stream['index']}"]

    cmd += [
        "-sn",
        "-dn",
        "-map_metadata",
        "-1",
        "-vf",
        vf_str,
        "-c:v",
        "libx264",
        "-profile:v",
        "high",
        "-level",
        "4.0",
        "-preset",
        args.preset,
        "-crf",
        str(args.crf),
        "-maxrate",
        args.maxrate,
        "-bufsize",
        args.bufsize,
        "-pix_fmt",
        "yuv420p",
        "-g",
        str(args.gop),
        "-keyint_min",
        "12",
        "-threads",
        "4",
    ]

    if a_stream is not None:
        if af_str:
            cmd += ["-af", af_str]
        cmd += [
            "-c:a",
            "aac",
            "-b:a",
            args.audio_bitrate,
            "-ar",
            "48000",
            "-ac",
            "1",
        ]
    else:
        cmd += ["-an"]

    cmd += ["-movflags", "+faststart", "-f", "mp4", str(tmp_out)]

    t0 = time.time()
    try:
        res = subprocess.run(cmd, capture_output=True, text=True)
    except KeyboardInterrupt:
        tmp_out.unlink(missing_ok=True)
        raise

    if res.returncode != 0 or not tmp_out.exists() or tmp_out.stat().st_size == 0:
        tmp_out.unlink(missing_ok=True)
        err_tail = (res.stderr or "").strip().splitlines()[-3:]
        hex_rc = f"0x{res.returncode & 0xFFFFFFFF:08X}"
        detail = " | ".join(err_tail) if err_tail else "(no stderr)"
        return "error", job, None, f"ffmpeg rc={res.returncode} ({hex_rc}): {detail}"

    os.replace(tmp_out, job.out_video)
    elapsed = time.time() - t0
    out_size = job.out_video.stat().st_size

    thumb_rel = None
    if args.thumbs:
        if extract_thumbnail(job.src, job.out_thumb, duration, v_info["index"]):
            thumb_rel = job.rel_thumb

    entry: dict[str, Any] = {
        "show": job.show_title,
        "show_key": job.show_key,
        "season": job.season,
        "episode": job.episode,
        "episode_end": job.episode_end,
        "title": job.title,
        "video": job.rel_video,
        "thumb": thumb_rel,
        "duration_sec": round(duration, 2),
        "view_w": land_w,
        "view_h": land_h,
        "stored_w": stored_w,
        "stored_h": stored_h,
        "rotate": args.rotate,
        "pre_rotated": args.rotate != "none",
        "out_size": out_size,
        "src_size": job.src_size,
        "src_mtime": job.src_mtime,
    }

    src_mb = job.src_size / (1024 * 1024)
    out_mb = out_size / (1024 * 1024)
    msg = (
        f"{land_w}x{land_h} (stored {stored_w}x{stored_h}) | {a_desc} | "
        f"{src_mb:.1f}MB -> {out_mb:.1f}MB in {elapsed:.1f}s"
    )
    return "ok", job, entry, msg


def check_dependencies() -> None:
    for tool in ("ffmpeg", "ffprobe"):
        if shutil.which(tool) is None:
            sys.exit(f"Error: '{tool}' not found on PATH. Install ffmpeg first.")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Preprocess Sonarr-organized TV shows for LittleFriend (Pi Zero 2 W)."
    )
    parser.add_argument("input", type=Path, help="Source TV root folder (e.g. ./TV)")
    parser.add_argument("output", type=Path, help="Output root folder (e.g. ./out or /video)")
    parser.add_argument(
        "--rotate",
        choices=("left", "right", "180", "none"),
        default="left",
        help="Pre-rotation baked into video (default: left = 90 CCW, matches xrandr -o left).",
    )
    parser.add_argument("--max-w", type=int, default=640, help="Viewing width (default: 640)")
    parser.add_argument("--max-h", type=int, default=480, help="Viewing height (default: 480)")
    parser.add_argument("--crf", type=int, default=22, help="x264 CRF quality (default: 22)")
    parser.add_argument("--preset", default="medium", help="x264 preset (default: medium)")
    parser.add_argument("--maxrate", default="2500k", help="Max video bitrate cap (default: 2500k)")
    parser.add_argument("--bufsize", default="5000k", help="VBV bufsize (default: 5000k)")
    parser.add_argument("--gop", type=int, default=48, help="Keyframe interval in frames (default: 48)")
    parser.add_argument("--audio-bitrate", default="96k", help="Mono AAC bitrate (default: 96k)")
    parser.add_argument("--no-loudnorm", action="store_true", help="Disable 2-pass loudnorm")
    parser.add_argument("--thumbs", action="store_true", help="Extract upright landscape JPEG thumbnails")
    parser.add_argument("--only", default=None, help="Only process shows matching this substring")
    parser.add_argument("--sample", type=int, default=0, help="Only process the first N episodes")
    parser.add_argument(
        "--jobs",
        type=int,
        default=max(1, (os.cpu_count() or 2) // 4),
        help="Parallel worker count (default: cpu_count // 4, pairs cleanly with -threads 4)",
    )
    parser.add_argument("--overwrite", action="store_true", help="Re-encode even if up to date")
    parser.add_argument("--dry-run", action="store_true", help="Show planned conversions without encoding")
    args = parser.parse_args()

    check_dependencies()

    input_root = args.input.resolve()
    output_root = args.output.resolve()
    if not input_root.is_dir():
        sys.exit(f"Error: Input directory not found: {input_root}")

    jobs = discover_jobs(input_root, output_root, only_show=args.only)
    if args.sample > 0:
        jobs = jobs[: args.sample]

    if not jobs:
        print("No matching video files found.")
        return

    manifest_path = output_root / "library.json"
    manifest = load_manifest(manifest_path)
    manifest["box"] = [args.max_w, args.max_h]
    manifest["rotate"] = args.rotate
    entries: dict[str, Any] = manifest.setdefault("entries", {})

    print(
        f"Found {len(jobs)} episode(s). Rotate={args.rotate}, Jobs={args.jobs}, DryRun={args.dry_run}"
    )

    counts = {"ok": 0, "skipped": 0, "dry_run": 0, "error": 0}
    total_out_bytes = 0

    try:
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            futures = [
                pool.submit(process_one, job, args, entries.get(job.rel_video))
                for job in jobs
            ]
            for idx, fut in enumerate(as_completed(futures), start=1):
                status, job, entry, msg = fut.result()
                counts[status] += 1
                print(f"[{idx}/{len(jobs)}] {status.upper():7s} | {job.rel_video} | {msg}")

                if entry is not None:
                    entries[job.rel_video] = entry
                    total_out_bytes += int(entry.get("out_size", 0))
                    if status == "ok" and not args.dry_run:
                        save_manifest_atomic(manifest_path, manifest)
    except KeyboardInterrupt:
        print("\nInterrupted! Cleaning up partial files...")
        for part in output_root.rglob("*.part.mp4"):
            part.unlink(missing_ok=True)
        for part in output_root.rglob("*.part.jpg"):
            part.unlink(missing_ok=True)
        if not args.dry_run:
            save_manifest_atomic(manifest_path, manifest)
        sys.exit(130)

    if not args.dry_run:
        save_manifest_atomic(manifest_path, manifest)

    print(
        f"\nDone: {counts['ok']} encoded, {counts['skipped']} skipped, "
        f"{counts['dry_run']} dry-run, {counts['error']} failed."
    )
    if counts["ok"]:
        print(f"Encoded output this run: {total_out_bytes / (1024 ** 3):.2f} GB")


if __name__ == "__main__":
    main()