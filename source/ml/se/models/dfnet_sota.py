"""SOTA causal 48 kHz speech enhancement model: Dual-Path ERB + Complex Multi-Frame Deep Filter (DFNetSota).

Architecture (~3.04 M parameters at default 48 kHz settings, 100% causal, 10 ms algorithmic STFT latency):
1. Dual-Branch Feature Extraction:
   - ERB branch (full-band 0..sr/2, `bands` ERB-spaced triangular bands): log10 band power ->
     per-band standardisation (mean/std via features()/set_normalisation()) -> 2-layer frequency
     Conv1d (1 -> enc_ch -> dp_ch, GroupNorm + SiLU) -> linear frequency projection to F_lat slots.
   - Complex Fine branch (0..df_max_hz, D bins rounded down to a multiple of 8): power-law
     compressed complex spectrum (rd*k, id*k) + log10(mag + 1e-6) = 3 channels [B, 3, T, D] ->
     3-stage strided frequency Causal Conv2d U-Net encoder (kernel (2, 3), explicit 1-frame left-pad
     from state, frequency strides 2, 2, 2, channels enc_ch -> 2*enc_ch -> dp_ch, per-frame
     GroupNorm + SiLU), saving encoder skips s1, s2, s3.
   - Fused at [B, T, F_lat, dp_ch].
2. Causal Dual-Path Time-Frequency Backbone (`dp_blocks` stacked blocks on [B, T, F_lat, dp_ch]):
   - Frequency path: LayerNorm -> BiGRU(dp_ch, dp_ch // 2, bidirectional=True) -> Linear + residual.
   - Time path: LayerNorm -> causal GRU(dp_ch, dp_ch) per frequency slot (state [1, B * F_lat, dp_ch])
     -> Linear + residual.
   - Channel FFN: LayerNorm -> Linear(dp_ch, 2 * dp_ch) -> SiLU -> Linear(2 * dp_ch, dp_ch) + residual.
3. Two-Stage Hybrid Decoder:
   - Stage 1 (full-band ERB gains + VAD): backbone + ERB encoder skip -> causal ERB GRU ->
     `gb [B, T, nb]` -> `G = fill_high(gb @ erb_inv)` -> `yr = re * G, yi = im * G`; plus
     frame-level VAD head `out_vad(backbone.mean(dim=2))`.
   - Stage 2 (0..df_max_hz complex multi-frame deep filter, `df_order` taps): global causal DF GRU ->
     3-stage ConvTranspose1d U-Net decoder (D/8 -> D/4 -> D/2 -> D) with skips s3, s2, s1 ->
     zero-initialized projection to `2 * df_order` tanh-bounded filter taps ->
     `Y[k, t] = X1[k, t] + sum_{i=0}^{df_order-1} C_i[k, t] * X1[k, t - i]`.

All of forward(), step(), and step_real() execute through `_core(re, im, state)` with flat tensor
states for exact offline/streaming/ONNX parity.
"""
from __future__ import annotations

import torch
import torch.nn as nn
import torch.nn.functional as F

from .base import EnhancerBase
from .erbdf import erb_centres, erb_matrix


def _gn(ch: int, max_groups: int = 8) -> int:
    g = min(max_groups, ch)
    while g > 1 and ch % g != 0:
        g -= 1
    return g


class CausalConv2dBlock(nn.Module):
    """Causal Conv2d over (time=2, freq=3) with frequency stride + per-frame GroupNorm + SiLU + refiner."""

    def __init__(self, cin: int, cout: int, fstride: int = 2):
        super().__init__()
        self.conv = nn.Conv2d(cin, cout, kernel_size=(2, 3), stride=(1, fstride), padding=(0, 1))
        self.norm1 = nn.GroupNorm(_gn(cout), cout)
        self.refine = nn.Conv1d(cout, cout, kernel_size=3, stride=1, padding=1)
        self.norm2 = nn.GroupNorm(_gn(cout), cout)
        self.act = nn.SiLU()

    def forward(self, x: torch.Tensor, cache: torch.Tensor):
        """x: [B, cin, T, F_in], cache: [B, cin, 1, F_in] -> y: [B, cout, T, F_out], new_cache."""
        x_cat = torch.cat([cache.to(x.dtype), x], dim=2)
        new_cache = x[:, :, -1:, :].to(cache.dtype)
        y = self.conv(x_cat)                                # [B, cout, T, F_out]
        B, C, T, Fq = y.shape
        yf = y.transpose(1, 2).reshape(B * T, C, Fq)        # normalize per frame so GroupNorm is causal
        yf = self.act(self.norm1(yf))
        yf = yf + self.act(self.norm2(self.refine(yf)))
        return yf.reshape(B, T, C, Fq).transpose(1, 2), new_cache


class DualPathBlock(nn.Module):
    """Causal Dual-Path Time-Frequency block: freq BiGRU -> causal time GRU -> channel FFN."""

    def __init__(self, ch: int):
        super().__init__()
        self.freq_norm = nn.LayerNorm(ch)
        self.freq_gru = nn.GRU(ch, ch // 2, batch_first=True, bidirectional=True)
        self.freq_proj = nn.Linear(ch, ch)

        self.time_norm = nn.LayerNorm(ch)
        self.time_gru = nn.GRU(ch, ch, batch_first=True)
        self.time_proj = nn.Linear(ch, ch)

        self.ffn_norm = nn.LayerNorm(ch)
        self.ffn = nn.Sequential(
            nn.Linear(ch, ch * 2),
            nn.SiLU(),
            nn.Linear(ch * 2, ch),
        )

    def forward(self, x: torch.Tensor, h_t: torch.Tensor):
        """x: [B, T, F_lat, C], h_t: [1, B * F_lat, C] -> x_out, h_new."""
        B, T, F_lat, C = x.shape

        zf = self.freq_norm(x).reshape(B * T, F_lat, C)
        zf, _ = self.freq_gru(zf)
        x = x + self.freq_proj(zf).reshape(B, T, F_lat, C)

        zt = self.time_norm(x).transpose(1, 2).contiguous().reshape(B * F_lat, T, C)
        zt, h_new = self.time_gru(zt, h_t.to(zt.dtype))
        x = x + self.time_proj(zt).reshape(B, F_lat, T, C).transpose(1, 2)

        x = x + self.ffn(self.ffn_norm(x))
        return x, h_new


class Conv1dGN(nn.Module):
    def __init__(self, cin: int, cout: int, kernel_size: int = 3, padding: int = 1):
        super().__init__()
        self.net = nn.Sequential(
            nn.Conv1d(cin, cout, kernel_size, stride=1, padding=padding),
            nn.GroupNorm(_gn(cout), cout),
            nn.SiLU(),
        )

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.net(x)


class Deconv1dGN(nn.Module):
    def __init__(self, cin: int, cout: int):
        super().__init__()
        self.net = nn.Sequential(
            nn.ConvTranspose1d(cin, cout, kernel_size=3, stride=2, padding=1, output_padding=1),
            nn.GroupNorm(_gn(cout), cout),
            nn.SiLU(),
        )

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.net(x)


class DFNetSota(EnhancerBase):
    def __init__(
        self,
        n_fft: int,
        sample_rate: int,
        speech_max_hz: float = 0.0,
        bands: int = 48,
        df_max_hz: float = 9600.0,
        df_order: int = 5,
        dp_blocks: int = 4,
        dp_ch: int = 96,
        enc_ch: int = 32,
        compress: float = 0.3,
        hf_lo_hz: float = 5000.0,
        hf_hi_hz: float = 7000.0,
    ):
        super().__init__(n_fft, sample_rate, speech_max_hz, hf_lo_hz, hf_hi_hz)
        if dp_ch % 2 != 0:
            raise ValueError("dp_ch must be even")
        if df_order < 0:
            raise ValueError("df_order must be >= 0")

        hz = sample_rate / n_fft
        V = self.speech_bins
        self.dp_blocks = dp_blocks
        self.dp_ch = dp_ch
        self.enc_ch = enc_ch
        self.order = df_order
        self.compress = compress
        self.feat_scale = n_fft / 2.0

        centres = erb_centres(V, hz, bands)
        self.nb = len(centres)
        w = erb_matrix(V, centres)
        self.register_buffer("erb_inv", w.t().contiguous())                      # [nb, V]
        self.register_buffer("erb_fwd", (w / w.sum(0, keepdim=True)).contiguous())  # [V, nb]
        self.register_buffer("mean", torch.zeros(self.nb))
        self.register_buffer("std", torch.ones(self.nb))

        self.D = (min(int(df_max_hz / hz), V) // 8) * 8 if df_order else 0
        self.F_lat = self.D // 8 if self.D >= 8 else 8

        # 1a. ERB Branch
        self.erb_conv1 = nn.Conv1d(1, enc_ch, kernel_size=3, stride=1, padding=1)
        self.erb_gn1 = nn.GroupNorm(_gn(enc_ch), enc_ch)
        self.erb_conv2 = nn.Conv1d(enc_ch, dp_ch, kernel_size=3, stride=1, padding=1)
        self.erb_gn2 = nn.GroupNorm(_gn(dp_ch), dp_ch)
        self.erb_act = nn.SiLU()
        self.erb_to_lat = nn.Linear(self.nb, self.F_lat)

        # 1b. Complex Fine Branch
        if self.D:
            self.fine_enc1 = CausalConv2dBlock(3, enc_ch, fstride=2)
            self.fine_enc2 = CausalConv2dBlock(enc_ch, 2 * enc_ch, fstride=2)
            self.fine_enc3 = CausalConv2dBlock(2 * enc_ch, dp_ch, fstride=2)

        # 2. Causal Dual-Path Backbone
        self.blocks = nn.ModuleList(DualPathBlock(dp_ch) for _ in range(dp_blocks))

        # 3a. Stage 1: Full-band ERB gains + VAD
        self.h_erb = 2 * dp_ch
        self.erb_in = nn.Linear(self.F_lat * dp_ch, self.h_erb)
        self.erb_gru = nn.GRU(self.h_erb, self.h_erb, batch_first=True)
        self.erb_skip_proj = nn.Sequential(
            nn.Conv1d(dp_ch, enc_ch, kernel_size=1),
            nn.SiLU(),
        )
        self.out_erb = nn.Sequential(
            nn.Linear(self.h_erb + self.nb * enc_ch, 256),
            nn.SiLU(),
            nn.Linear(256, self.nb),
        )
        self.out_vad = nn.Sequential(
            nn.Linear(dp_ch, dp_ch // 2),
            nn.SiLU(),
            nn.Linear(dp_ch // 2, 1),
        )

        # 3b. Stage 2: Complex Multi-Frame Deep Filter U-Net Decoder
        if self.D:
            self.h_df = 2 * dp_ch
            self.df_in = nn.Linear(self.F_lat * dp_ch, self.h_df)
            self.df_gru = nn.GRU(self.h_df, self.h_df, batch_first=True)
            self.df_out = nn.Linear(self.h_df, self.F_lat * dp_ch)

            self.dec3 = Conv1dGN(2 * dp_ch, dp_ch, kernel_size=1, padding=0)
            self.up1 = Deconv1dGN(dp_ch, 2 * enc_ch)
            self.dec2 = Conv1dGN(4 * enc_ch, 2 * enc_ch, kernel_size=3, padding=1)
            self.up2 = Deconv1dGN(2 * enc_ch, enc_ch)
            self.dec1 = Conv1dGN(2 * enc_ch, enc_ch, kernel_size=3, padding=1)
            self.up3 = Deconv1dGN(enc_ch, enc_ch)
            self.df_head = nn.Conv1d(enc_ch, 2 * df_order, kernel_size=3, stride=1, padding=1)
            nn.init.zeros_(self.df_head.weight)
            nn.init.zeros_(self.df_head.bias)

    # ---- features (train.py standardises ERB features from real batches) ----
    def _band_log(self, p: torch.Tensor) -> torch.Tensor:
        return torch.log10(p @ self.erb_fwd / self.feat_scale + 1e-10)

    def features(self, X: torch.Tensor) -> torch.Tensor:
        """complex [B, F, T] -> log10 band energy [B, T, bands]."""
        Xs = X[:, : self.speech_bins].transpose(1, 2)
        return self._band_log(Xs.real ** 2 + Xs.imag ** 2)

    @torch.no_grad()
    def set_normalisation(self, feats: torch.Tensor) -> None:
        f = feats.reshape(-1, feats.shape[-1])
        self.mean.copy_(f.mean(0))
        self.std.copy_(f.std(0) + 1e-3)

    # ---- unified real-arithmetic core used by forward(), step(), and step_real() ----
    def _extract_inputs(self, re: torch.Tensor, im: torch.Tensor):
        B, T, _ = re.shape
        V, D = self.speech_bins, self.D
        rs, is_ = re[..., :V], im[..., :V]
        fa = (self._band_log(rs ** 2 + is_ ** 2) - self.mean) / self.std
        if not D:
            return fa, None
        rd, id_ = rs[..., :D], is_[..., :D]
        p_d = rd ** 2 + id_ ** 2
        mag_d = torch.sqrt(p_d + 1e-12)
        k = (p_d + 1e-12) ** (0.5 * (self.compress - 1.0))
        log_mag = torch.log10(mag_d + 1e-6)
        fine_in = torch.stack([rd * k, id_ * k, log_mag], dim=1)   # [B, 3, T, D]
        return fa, fine_in

    def _core(self, re: torch.Tensor, im: torch.Tensor, state):
        """re, im [B, T, F]; flat tuple state -> (yr, yi, G, vad, new_state)."""
        B, T, _ = re.shape
        D, F_lat, dp_ch, enc_ch = self.D, self.F_lat, self.dp_ch, self.enc_ch

        in_amp = (torch.is_autocast_enabled() or torch.is_autocast_cpu_enabled()) and not torch.onnx.is_in_onnx_export()
        if in_amp:
            with torch.autocast(re.device.type, enabled=False):
                fa, fine_in = self._extract_inputs(re.float(), im.float())
        else:
            fa, fine_in = self._extract_inputs(re, im)

        # ERB branch
        e1 = self.erb_act(self.erb_gn1(self.erb_conv1(fa.reshape(B * T, 1, self.nb))))
        e2 = self.erb_act(self.erb_gn2(self.erb_conv2(e1)))         # [B * T, dp_ch, nb]
        erb_lat = self.erb_to_lat(e2).reshape(B, T, dp_ch, F_lat).permute(0, 1, 3, 2)

        # Unpack flat state
        idx = self.dp_blocks
        h_dps = state[:idx]
        h_erb = state[idx]
        idx += 1

        # Complex Fine branch
        if D:
            c1, c2, c3 = state[idx], state[idx + 1], state[idx + 2]
            h_df = state[idx + 3]
            idx += 4
            s1, c1_new = self.fine_enc1(fine_in, c1)
            s2, c2_new = self.fine_enc2(s1, c2)
            s3, c3_new = self.fine_enc3(s2, c3)
            x = s3.permute(0, 2, 3, 1) + erb_lat
        else:
            x = erb_lat

        # Causal Dual-Path Backbone
        new_h_dps = []
        for b_idx, blk in enumerate(self.blocks):
            x, h_dp_new = blk(x, h_dps[b_idx])
            new_h_dps.append(h_dp_new)

        # Stage 1: Full-band ERB gains + VAD
        x_flat = x.reshape(B, T, F_lat * dp_ch)
        q_erb = F.silu(self.erb_in(x_flat))
        erb_h, h_erb_new = self.erb_gru(q_erb, h_erb.to(q_erb.dtype))
        erb_skip = self.erb_skip_proj(e2).reshape(B, T, self.nb * enc_ch)
        gb = torch.sigmoid(self.out_erb(torch.cat([erb_h, erb_skip], dim=-1)))
        vad = self.out_vad(x.mean(dim=2))[..., 0]

        if in_amp:
            with torch.autocast(re.device.type, enabled=False):
                G = self.fill_high(gb.float() @ self.erb_inv)
                yr, yi = re.float() * G, im.float() * G
        else:
            G = self.fill_high(gb @ self.erb_inv)
            yr, yi = re * G, im * G

        if not D:
            return yr, yi, G, vad, tuple(new_h_dps) + (h_erb_new,)

        # Stage 2: Complex Multi-Frame Deep Filter
        q_df = F.silu(self.df_in(x_flat))
        df_ctx, h_df_new = self.df_gru(q_df, h_df.to(q_df.dtype))
        d = (x + self.df_out(df_ctx).reshape(B, T, F_lat, dp_ch)).permute(0, 1, 3, 2).reshape(B * T, dp_ch, F_lat)
        s3_bt = s3.transpose(1, 2).reshape(B * T, dp_ch, D // 8)
        s2_bt = s2.transpose(1, 2).reshape(B * T, 2 * enc_ch, D // 4)
        s1_bt = s1.transpose(1, 2).reshape(B * T, enc_ch, D // 2)

        d = self.dec3(torch.cat([d, s3_bt], dim=1))
        d = self.dec2(torch.cat([self.up1(d), s2_bt], dim=1))
        d = self.dec1(torch.cat([self.up2(d), s1_bt], dim=1))
        d = self.up3(d)
        c = torch.tanh(self.df_head(d)).reshape(B, T, 2, self.order, D)

        def _apply_df(yr_in, yi_in, c_in):
            ar, ai = yr_in[..., :D], yi_in[..., :D]
            if self.order == 1:
                cr, ci = c_in[:, :, 0, 0], c_in[:, :, 1, 0]
                sr, si = yr_in[..., :D], yi_in[..., :D]
                ar = ar + cr * sr - ci * si
                ai = ai + cr * si + ci * sr
                return torch.cat([ar, yr_in[..., D:]], dim=-1), torch.cat([ai, yi_in[..., D:]], dim=-1), ()
            hist_r, hist_i = state[idx], state[idx + 1]
            xr = torch.cat([hist_r.to(yr_in.dtype), yr_in[..., :D]], dim=1)
            xi = torch.cat([hist_i.to(yi_in.dtype), yi_in[..., :D]], dim=1)
            n = self.order - 1
            for i in range(self.order):
                sr, si = xr[:, n - i : n - i + T], xi[:, n - i : n - i + T]
                cr, ci = c_in[:, :, 0, i], c_in[:, :, 1, i]
                ar = ar + cr * sr - ci * si
                ai = ai + cr * si + ci * sr
            return (
                torch.cat([ar, yr_in[..., D:]], dim=-1),
                torch.cat([ai, yi_in[..., D:]], dim=-1),
                (xr[:, T:].to(hist_r.dtype), xi[:, T:].to(hist_i.dtype)),
            )

        if in_amp:
            with torch.autocast(re.device.type, enabled=False):
                yr, yi, hist_new = _apply_df(yr.float(), yi.float(), c.float())
        else:
            yr, yi, hist_new = _apply_df(yr, yi, c)

        new_state = tuple(new_h_dps) + (h_erb_new, c1_new, c2_new, c3_new, h_df_new) + hist_new
        return yr, yi, G, vad, new_state

    def init_state(self, batch: int, device=None):
        st = [torch.zeros(1, batch * self.F_lat, self.dp_ch, device=device) for _ in range(self.dp_blocks)]
        st.append(torch.zeros(1, batch, self.h_erb, device=device))
        if self.D:
            st.extend([
                torch.zeros(batch, 3, 1, self.D, device=device),
                torch.zeros(batch, self.enc_ch, 1, self.D // 2, device=device),
                torch.zeros(batch, 2 * self.enc_ch, 1, self.D // 4, device=device),
                torch.zeros(1, batch, self.h_df, device=device),
            ])
            if self.order > 1:
                st.extend([
                    torch.zeros(batch, self.order - 1, self.D, device=device),
                    torch.zeros(batch, self.order - 1, self.D, device=device),
                ])
        return tuple(st)

    def forward(self, X: torch.Tensor):
        Xt = X.transpose(1, 2)
        yr, yi, G, vad, _ = self._core(Xt.real, Xt.imag, self.init_state(X.shape[0], X.device))
        return torch.complex(yr.float(), yi.float()).transpose(1, 2), {"vad": vad, "gain": G.transpose(1, 2)}

    def step(self, x: torch.Tensor, state):
        """x: complex [B, F] (one frame)."""
        yr, yi, _, vad, state = self._core(x.real[:, None], x.imag[:, None], state)
        return torch.complex(yr[:, 0].float(), yi[:, 0].float()), state, torch.sigmoid(vad[:, 0])

    def step_real(self, re: torch.Tensor, im: torch.Tensor, *flat):
        """ONNX-friendly step (no complex tensors). re/im [B, F] -> (re, im, *state, vad prob)."""
        yr, yi, _, vad, state = self._core(re[:, None], im[:, None], self.unflat_state(flat))
        return (yr[:, 0], yi[:, 0], *state, torch.sigmoid(vad[:, 0]))

    def flat_state(self, state):
        return list(state)

    def unflat_state(self, flat):
        return tuple(flat)
