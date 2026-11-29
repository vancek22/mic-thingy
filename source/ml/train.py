"""Train a speech enhancement model on on-the-fly mixtures.

    python train.py --config configs/crn48k.yaml [train.batch=8 train.steps=20000 ...] [--resume runs/x/last.pt]

Writes <train.out_dir>/: config.yaml, log.csv (one row per log/validation step), last.pt, best.pt (best
validation SI-SDR), val/ (the fixed validation mixtures) and examples/ (before/after audio at each validation).
"""
from __future__ import annotations

import argparse
import contextlib
import csv
import math
import os
import time

import numpy as np
import torch
import yaml
from torch.utils.data import DataLoader

from se import audio as A
from se import checkpoint
from se.config import load_config, to_dict
from se.dataset import Corpus, MixDataset, build_val_set
from se.losses import EnhancementLoss, si_sdr
from se.metrics import Dnsmos
from se.models import build_model
from se.stft import Stft


def pick_device(name: str) -> torch.device:
    if name == "auto":
        return torch.device("cuda" if torch.cuda.is_available() else "cpu")
    return torch.device(name)


def lr_lambda(step: int, total: int, warmup: float) -> float:
    w = max(1, int(total * warmup))
    if step < w:
        return (step + 1) / w
    p = (step - w) / max(1, total - w)
    return 0.02 + 0.98 * 0.5 * (1 + math.cos(math.pi * min(1.0, p)))


class ModelEma:
    """Exponential moving average of model parameters (buffers copied directly)."""

    def __init__(self, model: torch.nn.Module, decay: float):
        self.decay = float(decay)
        raw = getattr(model, "_orig_mod", model)
        self.param_keys = {k for k, _ in raw.named_parameters()}
        self.shadow = {k: v.detach().clone() for k, v in raw.state_dict().items()}

    @torch.no_grad()
    def update(self, model: torch.nn.Module) -> None:
        raw = getattr(model, "_orig_mod", model)
        d = self.decay
        for k, v in raw.state_dict().items():
            s = self.shadow[k]
            if k in self.param_keys and s.is_floating_point():
                s.mul_(d).add_(v.detach().to(dtype=s.dtype, device=s.device), alpha=1.0 - d)
            else:
                s.copy_(v.detach().to(dtype=s.dtype, device=s.device))

    def state_dict(self) -> dict[str, torch.Tensor]:
        return {k: v.detach().clone() for k, v in self.shadow.items()}

    def load_state_dict(self, sd: dict[str, torch.Tensor]) -> None:
        for k, v in sd.items():
            if k in self.shadow:
                s = self.shadow[k]
                s.copy_(v.detach().to(dtype=s.dtype, device=s.device))

    @contextlib.contextmanager
    def apply(self, model: torch.nn.Module):
        raw = getattr(model, "_orig_mod", model)
        backup = {k: v.detach().clone() for k, v in raw.state_dict().items()}
        raw.load_state_dict(self.shadow, strict=True)
        try:
            yield raw
        finally:
            raw.load_state_dict(backup, strict=True)


def _resolve_resume_path(resume_arg: str | None, out_dir: str) -> str | None:
    if not resume_arg:
        return None
    if resume_arg == "auto":
        cand = os.path.join(out_dir, "last.pt")
        return cand if os.path.exists(cand) else None
    return resume_arg


@torch.no_grad()
def validate(model, stft, pairs, cfg, device, examples_dir=None, dnsmos=None):
    model.eval()
    gains, sdrs = [], []
    for i, (np_, cp) in enumerate(pairs):
        noisy = A.load(np_, cfg.data.sample_rate)
        clean = A.load(cp, cfg.data.sample_rate)
        x = torch.from_numpy(noisy)[None].to(device)
        Y, _ = model(stft(x))
        y = stft.inverse(Y, x.shape[-1])[0].cpu().numpy()
        if np.abs(clean).max() > 1e-5:
            a, b = si_sdr(torch.from_numpy(y)[None], torch.from_numpy(clean)[None]).item(), \
                si_sdr(torch.from_numpy(noisy)[None], torch.from_numpy(clean)[None]).item()
            sdrs.append(a)
            gains.append(a - b)
        if examples_dir and i < 4:
            A.write(os.path.join(examples_dir, f"{i:02d}_noisy.wav"), noisy, cfg.data.sample_rate)
            A.write(os.path.join(examples_dir, f"{i:02d}_enhanced.wav"), y, cfg.data.sample_rate)
    res = {"val_sisdr": float(np.mean(sdrs)), "val_sisdr_gain": float(np.mean(gains))}
    if dnsmos is not None and cfg.data.real_dirs:
        scores = []
        for f in A.list_audio(cfg.data.real_dirs)[:20]:
            x = torch.from_numpy(A.load(f, cfg.data.sample_rate))[None].to(device)
            Y, _ = model(stft(x))
            scores.append(dnsmos(stft.inverse(Y, x.shape[-1])[0].cpu().numpy(), cfg.data.sample_rate)["dnsmos_ovrl"])
        if scores:
            res["real_dnsmos_ovrl"] = float(np.mean(scores))
    model.train()
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", default="configs/crn48k.yaml")
    ap.add_argument("--resume", help="checkpoint path or 'auto' to resume from <out_dir>/last.pt if present")
    ap.add_argument("--dnsmos-dir", default="data/dnsmos", help="folder with sig_bak_ovr.onnx (optional)")
    ap.add_argument("overrides", nargs="*", help="key=value, e.g. train.batch=8")
    a = ap.parse_args()
    cfg = load_config(a.config, a.overrides)
    t = cfg.train
    os.makedirs(t.out_dir, exist_ok=True)
    with open(os.path.join(t.out_dir, "config.yaml"), "w", encoding="utf-8") as f:
        yaml.safe_dump(to_dict(cfg), f, sort_keys=False)
    torch.manual_seed(t.seed)
    if t.threads:
        torch.set_num_threads(t.threads)
    device = pick_device(t.device)
    use_amp = t.amp and device.type == "cuda"
    use_bf16 = bool(t.bf16 and use_amp and torch.cuda.is_available() and torch.cuda.is_bf16_supported())
    amp_dtype = torch.bfloat16 if use_bf16 else torch.float16
    use_scaler = use_amp and not use_bf16
    grad_accum = max(1, int(t.grad_accum))

    stft = Stft(cfg.stft.n_fft, cfg.stft.hop, cfg.stft.window).to(device)
    raw_model = build_model(cfg).to(device)
    crit = EnhancementLoss(cfg).to(device)
    n_par = sum(p.numel() for p in raw_model.parameters())
    amp_tag = f" + {'bf16' if use_bf16 else 'fp16'}" if use_amp else ""
    flags = (f" + accum({grad_accum})" if grad_accum > 1 else "") + (
        f" + ema({t.ema_decay})" if t.ema_decay > 0 else "") + (" + compile" if t.compile else "")
    print(f"model {cfg.model.name}: {n_par / 1e6:.2f} M parameters, {cfg.data.sample_rate} Hz, "
          f"latency {stft.latency() / cfg.data.sample_rate * 1000:.1f} ms, visible bins {raw_model.speech_bins}/{raw_model.F}, "
          f"device {device}{amp_tag}{flags}", flush=True)

    corpus = Corpus(cfg.data.speech_dirs, cfg.data.noise_dirs, cfg.data.rir_dirs)
    print(f"train corpus: {len(corpus.speech)} speech, {len(corpus.noise)} noise, {len(corpus.rir)} RIR files", flush=True)
    dl = DataLoader(MixDataset(cfg, corpus, t.seed), batch_size=t.batch, num_workers=cfg.data.num_workers,
                    persistent_workers=cfg.data.num_workers > 0, prefetch_factor=4 if cfg.data.num_workers else None,
                    pin_memory=device.type == "cuda")
    it = iter(dl)
    val_pairs = build_val_set(cfg, os.path.join(t.out_dir, "val"))
    dnsmos = None
    try:
        dnsmos = Dnsmos(a.dnsmos_dir)
    except Exception:
        pass

    opt = torch.optim.AdamW(raw_model.parameters(), lr=t.lr, weight_decay=t.weight_decay)
    sched = torch.optim.lr_scheduler.LambdaLR(opt, lambda s: lr_lambda(s, t.steps, t.warmup))
    scaler = torch.amp.GradScaler("cuda", enabled=use_scaler)
    step, best = 0, -1e9
    resume_path = _resolve_resume_path(a.resume, t.out_dir)
    if a.resume == "auto" and resume_path is None:
        print(f"--resume auto: no checkpoint at {os.path.join(t.out_dir, 'last.pt')}, starting fresh", flush=True)

    if resume_path:
        ck = torch.load(resume_path, map_location=device, weights_only=True)
        raw_model.load_state_dict(ck["model"])
        if ck.get("opt"):
            opt.load_state_dict(ck["opt"])
        if ck.get("sched"):
            sched.load_state_dict(ck["sched"])
        if ck.get("scaler") and use_scaler:
            scaler.load_state_dict(ck["scaler"])
        step = ck["step"]
        best = ck["best"] if ck.get("best") is not None else -1e9
        ema = ModelEma(raw_model, t.ema_decay) if t.ema_decay > 0 else None
        if ema is not None and ck.get("ema_state_dict") is not None:
            ema.load_state_dict(ck["ema_state_dict"])
        print(f"resumed from {resume_path} at step {step} (best {best:.3f})", flush=True)
    else:
        if hasattr(raw_model, "set_normalisation"):            # nsnet / erbdf / dfnet_sota: feature standardisation
            feats = [raw_model.features(stft(next(it)[0].to(device))) for _ in range(4)]
            raw_model.set_normalisation(torch.cat(feats, 1))
        ema = ModelEma(raw_model, t.ema_decay) if t.ema_decay > 0 else None

    if step >= t.steps:
        print(f"already at step {step} >= {t.steps}; nothing to do", flush=True)
        return

    train_model = torch.compile(raw_model) if t.compile else raw_model

    log_path = os.path.join(t.out_dir, "log.csv")
    new_log = not os.path.exists(log_path) or not resume_path
    with open(log_path, "w" if new_log else "a", newline="", encoding="utf-8") as logf:
        log = csv.writer(logf)
        if new_log:
            log.writerow(["step", "time_s", "lr", "loss", "mrstft", "sisdr", "spec", "asym", "vad",
                          "val_sisdr", "val_sisdr_gain", "real_dnsmos_ovrl"])
        t0, run = time.time(), None
        train_model.train()
        while step < t.steps:
            opt.zero_grad(set_to_none=True)
            step_loss = 0.0
            parts_acc: dict[str, float] = {}
            for _ in range(grad_accum):
                noisy, clean, vad = (z.to(device, non_blocking=True) for z in next(it))
                X, Xc = stft(noisy), stft(clean)
                with torch.autocast(device.type, dtype=amp_dtype, enabled=use_amp):
                    Y, extras = train_model(X)
                Y = Y.to(torch.complex64)
                est = stft.inverse(Y, noisy.shape[-1])
                loss, parts = crit(est, clean, noisy, Y, Xc, extras, vad, raw_model.speech_bins)
                scaled_loss = loss / grad_accum
                if use_scaler:
                    scaler.scale(scaled_loss).backward()
                else:
                    scaled_loss.backward()
                step_loss += float(loss.detach()) / grad_accum
                for k, v in parts.items():
                    parts_acc[k] = parts_acc.get(k, 0.0) + v / grad_accum
            if use_scaler:
                scaler.unscale_(opt)
            torch.nn.utils.clip_grad_norm_(raw_model.parameters(), t.grad_clip)
            if use_scaler:
                scaler.step(opt)
                scaler.update()
            else:
                opt.step()
            sched.step()
            if ema is not None:
                ema.update(raw_model)
            step += 1
            run = step_loss if run is None else 0.98 * run + 0.02 * step_loss
            if step % t.log_every == 0:
                print(f"step {step} loss {run:.4f} " + " ".join(f"{k} {v:.3f}" for k, v in parts_acc.items())
                      + f" lr {sched.get_last_lr()[0]:.2e} {time.time() - t0:.0f}s", flush=True)
                log.writerow([step, round(time.time() - t0), sched.get_last_lr()[0], run, parts_acc.get("mrstft"),
                              parts_acc.get("sisdr"), parts_acc.get("spec"), parts_acc.get("asym"),
                              parts_acc.get("vad"), "", "", ""])
                logf.flush()
            if step % t.val_every == 0 or step == t.steps:
                ex = os.path.join(t.out_dir, "examples", f"step{step:06d}")
                if ema is not None:
                    with ema.apply(raw_model):
                        r = validate(raw_model, stft, val_pairs, cfg, device, ex, dnsmos)
                else:
                    r = validate(raw_model, stft, val_pairs, cfg, device, ex, dnsmos)
                train_model.train()
                print(f"VAL step {step}: " + ", ".join(f"{k} {v:.3f}" for k, v in r.items()), flush=True)
                log.writerow([step, round(time.time() - t0), "", "", "", "", "", "", "",
                              r["val_sisdr"], r["val_sisdr_gain"], r.get("real_dnsmos_ovrl", "")])
                logf.flush()
                if r["val_sisdr"] > best:
                    best = r["val_sisdr"]
                    checkpoint.save(os.path.join(t.out_dir, "best.pt"), raw_model, cfg, step, best=best, ema=ema)
            if step % t.ckpt_every == 0 or step == t.steps:
                checkpoint.save(os.path.join(t.out_dir, "last.pt"), raw_model, cfg, step, opt, sched, best,
                                ema=ema, scaler=scaler if use_scaler else None)


if __name__ == "__main__":
    main()
