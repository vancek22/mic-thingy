"""Download training/evaluation data into data/ (see README for sizes and licences).

    python download_data.py --small            # LibriSpeech dev/test + train-clean-100, OpenSLR 28, DEMAND, DNSMOS
    python download_data.py --fullband48k      # VCTK 0.92 (48 kHz, 99 train / 10 val speakers), OpenSLR 28, DEMAND, DNSMOS
    python download_data.py --fullband48k --no-demand   # VCTK + OpenSLR 28 + DNSMOS (CC BY / Apache 2.0 / MIT only)
    python download_data.py --vctk-only        # VCTK 0.92 only (auto-split into vctk_train/ and vctk_val/)
    python download_data.py --dnsmos-only      # DNSMOS P.835 ONNX models only
    python download_data.py --librispeech dev-clean test-clean --rirs --dnsmos
    python download_data.py --demand --demand-rate 16k

Everything lands in data/ (git-ignored). Archives are deleted after extraction unless --keep.
The full Microsoft DNS Challenge set (~1 TB) is fetched with Microsoft's own scripts - see README.
"""
from __future__ import annotations

import argparse
import ntpath
import os
import shutil
import stat
import sys
import tarfile
import urllib.error
import urllib.request
import zipfile

LIBRISPEECH = "https://www.openslr.org/resources/12/{}.tar.gz"                  # CC BY 4.0
# Official Microsoft DNS4 public Azure CDN mirror of VCTK 48 kHz (never blocks Colab/Kaggle cloud IPs)
VCTK_DNS4 = (
    "https://dns4public.blob.core.windows.net/dns4archive/datasets_fullband/"
    "clean_fullband/datasets_fullband.clean_fullband.vctk_wav48_silence_trimmed_{:03d}.tar.bz2"
)
VCTK_DNS4_SHARDS = 5
RIRS_NOISES = "https://www.openslr.org/resources/28/rirs_noises.zip"           # Apache 2.0
DEMAND = "https://zenodo.org/api/records/1227121/files/{}_{}.zip/content"      # CC BY-SA 3.0
DEMAND_ENVS = ["DKITCHEN", "DLIVING", "DWASHING", "NFIELD", "NPARK", "NRIVER", "OHALLWAY", "OMEETING", "OOFFICE",
               "PCAFETER", "PRESTO", "PSTATION", "SCAFE", "SPSQUARE", "STRAFFIC", "TBUS", "TCAR", "TMETRO"]
DEMAND_VAL = {"OMEETING", "PSTATION", "TBUS"}                                 # held out for validation
DNSMOS = "https://github.com/microsoft/DNS-Challenge/raw/master/DNSMOS/DNSMOS/{}"  # CC BY 4.0 (repo licence: MIT/CC)
AUDIO_EXT = (".wav", ".flac", ".mp3", ".ogg")
VCTK_VAL_SPEAKERS = 10


def fetch(url: str, dst: str) -> str:
    """Download `url` to `dst` with HTTP Range resume support via `<dst>.part`."""
    if os.path.exists(dst):
        return dst
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    tmp = dst + ".part"
    existing = os.path.getsize(tmp) if os.path.exists(tmp) else 0
    headers = {"User-Agent": "speech-enhancement-downloader"}
    if existing > 0:
        headers["Range"] = f"bytes={existing}-"
        print(f"resuming {url} from {existing / 1e6:.1f} MB")
    else:
        print(f"downloading {url}")
    req = urllib.request.Request(url, headers=headers)
    try:
        r = urllib.request.urlopen(req, timeout=60)
    except urllib.error.HTTPError as e:
        if e.code == 416 and existing > 0:
            cr = (e.headers.get("Content-Range") or "").strip()
            if cr.startswith("bytes */"):
                try:
                    if int(cr.split("/", 1)[1]) == existing:
                        os.replace(tmp, dst)
                        return dst
                except ValueError:
                    pass
            # Server rejected Range (e.g. file changed): restart cleanly.
            os.remove(tmp)
            return fetch(url, dst)
        raise
    with r:
        ctype = (r.headers.get("Content-Type") or "").lower()
        if "text/html" in ctype:
            raise RuntimeError(f"expected archive/binary from {url}, got Content-Type: {ctype}")
        is_partial = getattr(r, "status", None) == 206 or r.getcode() == 206
        mode = "ab" if (existing > 0 and is_partial) else "wb"
        done = existing if mode == "ab" else 0
        rem = int(r.headers.get("Content-Length") or 0)
        total = (done + rem) if rem else 0
        with open(tmp, mode) as f:
            while True:
                b = r.read(1 << 20)
                if not b:
                    break
                f.write(b)
                done += len(b)
                if total:
                    sys.stdout.write(f"\r  {done / 1e6:8.1f} / {total / 1e6:.1f} MB ({100.0 * done / total:5.1f}%)")
                    sys.stdout.flush()
                else:
                    sys.stdout.write(f"\r  {done / 1e6:8.1f} MB")
                    sys.stdout.flush()
    print()
    os.replace(tmp, dst)
    return dst


def _check_archive_relpath(name: str) -> None:
    """Reject absolute paths, Windows backslashes, drive letters, and `..` segments."""
    if not name:
        return
    if "\\" in name or name.startswith("/") or ntpath.splitdrive(name)[0] or os.path.splitdrive(name)[0]:
        raise RuntimeError(f"unsafe path in archive: {name}")
    if ".." in name.split("/"):
        raise RuntimeError(f"unsafe path in archive: {name}")


def extract(archive: str, dst: str, keep: bool) -> None:
    print(f"extracting {os.path.basename(archive)}")
    dst_real = os.path.realpath(dst)
    os.makedirs(dst_real, exist_ok=True)
    if archive.endswith(".zip"):
        with zipfile.ZipFile(archive) as z:
            for info in z.infolist():                       # no absolute paths / .. escapes / symlinks
                m = info.filename
                _check_archive_relpath(m)
                if stat.S_ISLNK(info.external_attr >> 16):
                    raise RuntimeError(f"unsafe symlink in archive: {m}")
                target = os.path.realpath(os.path.join(dst_real, m))
                if os.path.commonpath([dst_real, target]) != dst_real:
                    raise RuntimeError(f"unsafe path in archive: {m}")
            z.extractall(dst_real)
    else:
        with tarfile.open(archive) as t:
            if hasattr(tarfile, "data_filter"):
                t.extractall(dst_real, filter="data")
            else:
                for m in t.getmembers():
                    _check_archive_relpath(m.name)
                    if m.issym() or m.islnk():
                        raise RuntimeError(f"unsafe link in archive: {m.name}")
                    target = os.path.realpath(os.path.join(dst_real, m.name))
                    if os.path.commonpath([dst_real, target]) != dst_real:
                        raise RuntimeError(f"unsafe path in archive: {m.name}")
                t.extractall(dst_real)
    if not keep:
        os.remove(archive)


def _dir_has_audio(path: str) -> bool:
    for _, _, files in os.walk(path):
        if any(fn.lower().endswith(AUDIO_EXT) for fn in files):
            return True
    return False


def _find_vctk_speech_root(tmpdir: str) -> str:
    """Locate the directory containing per-speaker folders inside extracted VCTK."""
    for preferred in ("vctk_wav48_silence_trimmed", "wav48_silence_trimmed", "wav48"):
        for r, dirs, _ in os.walk(tmpdir):
            if preferred in dirs:
                cand = os.path.join(r, preferred)
                if any(os.path.isdir(os.path.join(cand, d)) for d in os.listdir(cand)):
                    return cand
    for r, dirs, _ in os.walk(tmpdir):
        audio_subdirs = [d for d in dirs if _dir_has_audio(os.path.join(r, d))]
        if len(audio_subdirs) >= 10:
            return r
    raise RuntimeError(f"could not locate VCTK speaker folders inside {tmpdir}")


def download_vctk(root: str, keep: bool) -> None:
    """Download VCTK 48 kHz (DNS4 Azure CDN shards) and split speakers into vctk_train/ and vctk_val/."""
    train_dir = os.path.join(root, "vctk_train")
    val_dir = os.path.join(root, "vctk_val")
    if (os.path.isdir(train_dir) and os.path.isdir(val_dir)
            and any(os.scandir(train_dir)) and any(os.scandir(val_dir))):
        print("VCTK 48 kHz: present (vctk_train / vctk_val)")
        return

    tmpdir = os.path.join(root, "_vctk_tmp")
    os.makedirs(tmpdir, exist_ok=True)
    for i in range(VCTK_DNS4_SHARDS):
        marker = os.path.join(tmpdir, f".shard_{i:03d}.done")
        if os.path.exists(marker):
            print(f"VCTK shard {i + 1}/{VCTK_DNS4_SHARDS}: already extracted")
            continue
        url = VCTK_DNS4.format(i)
        archive = fetch(url, os.path.join(root, f"vctk_48k_{i:03d}.tar.bz2"))
        extract(archive, tmpdir, keep)
        with open(marker, "w", encoding="utf-8") as mf:
            mf.write("ok\n")

    speech_root = _find_vctk_speech_root(tmpdir)
    speakers = sorted(
        d for d in os.listdir(speech_root)
        if os.path.isdir(os.path.join(speech_root, d)) and _dir_has_audio(os.path.join(speech_root, d))
    )
    if len(speakers) < 2:
        raise RuntimeError(f"expected >= 2 VCTK speakers in {speech_root}, found {len(speakers)}")

    n_val = min(VCTK_VAL_SPEAKERS, max(1, len(speakers) // 10))
    train_speakers = speakers[:-n_val]
    val_speakers = speakers[-n_val:]

    os.makedirs(train_dir, exist_ok=True)
    os.makedirs(val_dir, exist_ok=True)
    for spk in train_speakers:
        dst = os.path.join(train_dir, spk)
        if os.path.exists(dst):
            shutil.rmtree(dst)
        shutil.move(os.path.join(speech_root, spk), dst)
    for spk in val_speakers:
        dst = os.path.join(val_dir, spk)
        if os.path.exists(dst):
            shutil.rmtree(dst)
        shutil.move(os.path.join(speech_root, spk), dst)

    shutil.rmtree(tmpdir, ignore_errors=True)
    print(f"VCTK 0.92 split: {len(train_speakers)} train speakers -> {train_dir}, "
          f"{len(val_speakers)} held-out val speakers ({', '.join(val_speakers)}) -> {val_dir}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="data")
    ap.add_argument("--small", action="store_true", help="the recommended single-machine set (~9 GB download)")
    ap.add_argument("--fullband48k", action="store_true",
                    help="full-band 48 kHz cloud set: VCTK 0.92 + OpenSLR 28 + DEMAND + DNSMOS")
    ap.add_argument("--vctk", action="store_true", help="VCTK Corpus 0.92 (48 kHz, 109 speakers, CC BY 4.0)")
    ap.add_argument("--vctk-only", action="store_true", help="only download and split VCTK Corpus 0.92")
    ap.add_argument("--no-demand", action="store_true",
                    help="skip DEMAND (CC BY-SA 3.0) when using --small or --fullband48k")
    ap.add_argument("--librispeech", nargs="*", default=None, help="splits, e.g. dev-clean test-clean train-clean-100")
    ap.add_argument("--rirs", action="store_true", help="OpenSLR 28 room impulse responses + point-source noises (1.3 GB)")
    ap.add_argument("--demand", action="store_true", help="DEMAND multi-channel environment noise (channel 1 used)")
    ap.add_argument("--demand-rate", default="48k", choices=["48k", "16k"])
    ap.add_argument("--dnsmos", action="store_true", help="DNSMOS P.835 ONNX model")
    ap.add_argument("--dnsmos-only", action="store_true", help="only download DNSMOS P.835 ONNX models")
    ap.add_argument("--keep", action="store_true", help="keep downloaded archives")
    a = ap.parse_args()

    if a.dnsmos_only:
        a.dnsmos = True
    elif a.vctk_only:
        a.vctk = True
    else:
        if a.small:
            a.librispeech = a.librispeech or ["dev-clean", "test-clean", "train-clean-100"]
            a.rirs = True
            a.demand = not a.no_demand
            a.dnsmos = True
        if a.fullband48k:
            a.vctk = True
            a.rirs = True
            a.demand = not a.no_demand
            a.dnsmos = True

    os.makedirs(a.root, exist_ok=True)

    if a.vctk:
        download_vctk(a.root, a.keep)

    for split in a.librispeech or []:
        if os.path.isdir(os.path.join(a.root, "LibriSpeech", split)):
            print(f"LibriSpeech {split}: present")
            continue
        extract(fetch(LIBRISPEECH.format(split), os.path.join(a.root, f"{split}.tar.gz")), a.root, a.keep)

    if a.rirs:
        if os.path.isdir(os.path.join(a.root, "RIRS_NOISES")):
            print("RIRS_NOISES: present")
        else:
            extract(fetch(RIRS_NOISES, os.path.join(a.root, "rirs_noises.zip")), a.root, a.keep)

    if a.demand:
        for env in DEMAND_ENVS:
            dst = os.path.join(a.root, "demand_val" if env in DEMAND_VAL else "demand_train")
            if os.path.isdir(os.path.join(dst, env)):
                continue
            tmpdir = os.path.join(a.root, "_demand_tmp")
            extract(fetch(DEMAND.format(env, a.demand_rate), os.path.join(a.root, f"{env}_{a.demand_rate}.zip")), tmpdir, a.keep)
            # keep one microphone (ch01) per environment: 16 nearly identical channels add nothing
            src = next((os.path.join(r, f) for r, _, fs in os.walk(tmpdir) for f in fs if f.lower() == "ch01.wav"), None)
            os.makedirs(os.path.join(dst, env), exist_ok=True)
            if src:
                shutil.move(src, os.path.join(dst, env, "ch01.wav"))
            shutil.rmtree(tmpdir, ignore_errors=True)
            print(f"DEMAND {env} -> {dst}")

    if a.dnsmos:
        d = os.path.join(a.root, "dnsmos")
        os.makedirs(d, exist_ok=True)
        for f in ("sig_bak_ovr.onnx", "model_v8.onnx"):
            fetch(DNSMOS.format(f), os.path.join(d, f))

    os.makedirs(os.path.join(a.root, "real"), exist_ok=True)
    print("done. Put your own noisy recordings (no reference needed) into data/real for DNSMOS during validation.")


if __name__ == "__main__":
    main()
