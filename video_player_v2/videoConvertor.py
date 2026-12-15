import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path


def find_executable(name: str, script_dir: Path) -> str | None:
    local_exe = script_dir / f"{name}.exe"
    if local_exe.is_file():
        return str(local_exe)
    local_bin = script_dir / name
    if local_bin.is_file():
        return str(local_bin)
    on_path = shutil.which(name)
    if on_path:
        return on_path
    for p in [
        Path(r"C:\ffmpeg\bin") / f"{name}.exe",
        Path(r"C:\Program Files\ffmpeg\bin") / f"{name}.exe",
        Path(r"C:\Program Files (x86)\ffmpeg\bin") / f"{name}.exe",
    ]:
        if p.is_file():
            return str(p)
    return None


def get_video_dimensions(input_path: Path, script_dir: Path, ffmpeg_exe: str) -> tuple[int, int]:
    ffprobe_exe = find_executable("ffprobe", script_dir)
    if ffprobe_exe:
        res = subprocess.run(
            [
                ffprobe_exe, "-v", "error", "-select_streams", "v:0",
                "-show_entries", "stream=width,height", "-of", "json", str(input_path),
            ],
            capture_output=True, text=True, check=True,
        )
        streams = json.loads(res.stdout).get("streams", [])
        if streams:
            return int(streams[0]["width"]), int(streams[0]["height"])

    res = subprocess.run([ffmpeg_exe, "-i", str(input_path)], capture_output=True, text=True)
    match = re.search(r"Video:.*?,\s*(\d{2,5})x(\d{2,5})(?:[\s,]|$)", res.stderr)
    if not match:
        raise RuntimeError(f"Could not detect dimensions for: {input_path}")
    return int(match.group(1)), int(match.group(2))


def calc_scaled_height(src_w: int, src_h: int, fixed_w: int) -> int:
    scaled_h = round((src_h * fixed_w) / src_w)
    scaled_h = max(16, (scaled_h // 16) * 16)
    return scaled_h


def resolve_input_videos(script_dir: Path, explicit_input: str | None) -> list[Path]:
    if explicit_input:
        candidate = Path(explicit_input)
        if not candidate.is_absolute():
            script_rel = script_dir / candidate
            candidate = script_rel if script_rel.exists() else Path.cwd() / candidate
        if not candidate.is_file():
            raise FileNotFoundError(f"Input file not found: {candidate}")
        return [candidate.resolve()]

    mp4_files = sorted(
        [p.resolve() for p in script_dir.iterdir() if p.is_file() and p.suffix.lower() == ".mp4"],
        key=lambda p: p.name.lower(),
    )
    if not mp4_files:
        raise FileNotFoundError(f"No .mp4 files found in script folder: {script_dir}")
    return mp4_files


def convert_media(
    input_path: Path,
    out_mjp: Path,
    script_dir: Path,
    fixed_width: int = 320,
    fps: int = 30,
    jpeg_q: int = 10,
    sample_rate: int = 22050,
) -> None:
    ffmpeg_exe = find_executable("ffmpeg", script_dir)
    if not ffmpeg_exe:
        raise FileNotFoundError("ffmpeg.exe not found.")

    src_w, src_h = get_video_dimensions(input_path, script_dir, ffmpeg_exe)
    out_w = (fixed_width // 16) * 16
    out_h = calc_scaled_height(src_w, src_h, out_w)

    with tempfile.TemporaryDirectory() as tmpdir:
        frame_pattern = os.path.join(tmpdir, "frame_%06d.jpg")
        tmp_pcm = os.path.join(tmpdir, "audio.pcm")

        video_cmd = [
            ffmpeg_exe, "-y", "-i", str(input_path),
            "-vf", f"fps={fps},scale={out_w}:{out_h}:flags=fast_bilinear",
            "-pix_fmt", "yuvj420p",
            "-q:v", str(jpeg_q),
            "-f", "image2", frame_pattern,
        ]
        subprocess.run(video_cmd, check=True)

        audio_cmd = [
            ffmpeg_exe, "-y", "-i", str(input_path),
            "-vn", "-ac", "1", "-ar", str(sample_rate),
            "-f", "s16le", tmp_pcm,
        ]
        subprocess.run(audio_cmd, check=True)

        frames = sorted(f for f in os.listdir(tmpdir) if f.endswith(".jpg"))
        pcm_data = Path(tmp_pcm).read_bytes() if os.path.exists(tmp_pcm) else b""

        bytes_per_frame_exact = (sample_rate * 2) / fps
        pcm_cursor = 0
        max_frame_bytes = 0

        out_mjp.parent.mkdir(parents=True, exist_ok=True)
        with open(out_mjp, "wb") as mjp_out:
            mjp_out.write(struct.pack("<4sHHHI", b"MJP2", out_w, out_h, fps, sample_rate))

            for idx, fname in enumerate(frames):
                jpeg_bytes = Path(os.path.join(tmpdir, fname)).read_bytes()
                j_size = len(jpeg_bytes)
                max_frame_bytes = max(max_frame_bytes, j_size)

                next_pcm_end = min(len(pcm_data), int(round((idx + 1) * bytes_per_frame_exact)))
                next_pcm_end &= ~1
                aud_slice = pcm_data[pcm_cursor:next_pcm_end]
                pcm_cursor = next_pcm_end
                a_size = len(aud_slice)

                mjp_out.write(struct.pack("<II", j_size, a_size))
                mjp_out.write(jpeg_bytes)
                if a_size > 0:
                    mjp_out.write(aud_slice)

        print(f"Done! {out_mjp.name} | {out_w}x{out_h} @ {fps}fps | Frames: {len(frames)} | Max JPEG: {max_frame_bytes} B")


def main() -> None:
    script_dir = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description="Convert all MP4 files in folder to separate interleaved MJP2 files.")
    parser.add_argument("input_mp4", nargs="?", default=None, help="Optional single MP4 file; omit to convert all MP4s in folder.")
    parser.add_argument("--out-dir", default=None, help="Output directory (default: same folder as script)")
    parser.add_argument("--width", type=int, default=320, help="Video width (default: 320)")
    parser.add_argument("--fps", type=int, default=30, help="Target FPS (default: 30)")
    parser.add_argument("--quality", type=int, default=10, help="JPEG -q:v (default: 10)")
    parser.add_argument("--rate", type=int, default=22050, help="PCM sample rate (default: 22050)")
    args = parser.parse_args()

    input_paths = resolve_input_videos(script_dir, args.input_mp4)
    out_dir = Path(args.out_dir).resolve() if args.out_dir else script_dir

    print(f"Found {len(input_paths)} MP4 file(s) to convert...\n")
    for idx, input_path in enumerate(input_paths, start=1):
        out_mjp = (out_dir / f"{input_path.stem}.mjp").resolve()
        print(f"[{idx}/{len(input_paths)}] Converting '{input_path.name}' -> '{out_mjp.name}'...")
        convert_media(
            input_path=input_path,
            out_mjp=out_mjp,
            script_dir=script_dir,
            fixed_width=args.width,
            fps=args.fps,
            jpeg_q=args.quality,
            sample_rate=args.rate,
        )
        print()


if __name__ == "__main__":
    main()
