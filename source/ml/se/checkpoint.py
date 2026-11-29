"""Checkpoints carry the full config, so inference/export need only the .pt file."""
from __future__ import annotations

import os

import torch

from .config import Config, _merge, to_dict
from .models import build_model
from .stft import Stft


def save(
    path: str,
    model,
    cfg: Config,
    step: int,
    opt=None,
    sched=None,
    best: float | None = None,
    ema=None,
    scaler=None,
) -> None:
    raw = getattr(model, "_orig_mod", model)
    ema_sd = None
    if ema is not None:
        ema_sd = ema.state_dict() if hasattr(ema, "state_dict") else ema
    tmp = f"{path}.tmp"
    torch.save(
        {
            "model": raw.state_dict(),
            "ema_state_dict": ema_sd,
            "config": to_dict(cfg),
            "step": step,
            "opt": opt.state_dict() if opt is not None else None,
            "sched": sched.state_dict() if sched is not None else None,
            "scaler": scaler.state_dict() if scaler is not None else None,
            "best": best,
        },
        tmp,
    )
    os.replace(tmp, path)


def load(path: str, device: str = "cpu", use_ema: bool = True):
    """-> (model in eval mode, cfg, stft module, raw checkpoint dict)"""
    ck = torch.load(path, map_location=device, weights_only=True)
    cfg = _merge(Config(), ck["config"])
    model = build_model(cfg)
    if use_ema and ck.get("ema_state_dict") is not None:
        sd = ck["ema_state_dict"]
    else:
        sd = ck["model"] if "model" in ck else ck["state_dict"]
    model.load_state_dict(sd)
    model.to(device).eval()
    stft = Stft(cfg.stft.n_fft, cfg.stft.hop, cfg.stft.window).to(device)
    return model, cfg, stft, ck
