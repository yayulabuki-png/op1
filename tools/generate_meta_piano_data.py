#!/usr/bin/env python3
"""Build the measured Meta Piano parameter bank used by the OP1 additive engine.

The full 24-bit PCM WAV release is the measurement source. The runtime does not
ship the multi-gigabyte recording archive: this tool extracts compact per-key,
per-velocity partial, envelope, pitch, stereo, and noise measurements.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
import re
import statistics
import sys
import urllib.request
import zipfile
from pathlib import Path

import numpy as np
import soundfile as sf

RELEASE_REPO = "facebookincubator/Meta-open-sound"
RELEASE_TAG = "meta-piano-v1.0.1"
ASSET_HINT = "meta-piano-wav"
EXPECTED_KEYS = range(21, 109)
LAYERS = range(1, 5)
PARTIAL_COUNT = 32
NOISE_EDGES = (40.0, 100.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0)
BODY_FALLBACK = (52.0, 78.0, 105.0, 138.0, 180.0, 235.0, 305.0, 400.0, 520.0, 680.0)
NOTE_SEMITONES = {
    "C": 0, "Cs": 1, "D": 2, "Ds": 3, "E": 4, "F": 5,
    "Fs": 6, "G": 7, "Gs": 8, "A": 9, "As": 10, "B": 11,
}
NAME_RE = re.compile(
    r"INSPiano_Vel(?P<vel>[0-9]{2})_(?P<note>Cs|Ds|Fs|Gs|As|[A-G])(?P<oct>-?[0-9]+)_01\.wav$",
    re.IGNORECASE,
)


def parse_filename(name: str):
    match = NAME_RE.search(Path(name).name)
    if not match:
        raise ValueError(f"unrecognized sample name: {name}")
    token = match.group("note")
    token = token[0].upper() + token[1:].lower()
    midi = (int(match.group("oct")) + 1) * 12 + NOTE_SEMITONES[token]
    layer = int(match.group("vel"))
    if midi not in EXPECTED_KEYS or layer not in LAYERS:
        raise ValueError(f"key/layer outside Meta Piano map: {name}")
    return midi, layer


def expected_frequency(midi: int) -> float:
    return 440.0 * 2.0 ** ((midi - 69) / 12.0)


def rms(x: np.ndarray) -> float:
    return float(np.sqrt(np.mean(np.square(x, dtype=np.float64)) + 1e-30))


def frame_envelope(x: np.ndarray, sr: int, frame_ms: float = 5.0):
    frame = max(1, int(round(sr * frame_ms / 1000.0)))
    count = int(math.ceil(len(x) / frame))
    padded = np.zeros(count * frame, dtype=np.float64)
    padded[:len(x)] = x
    return np.sqrt(np.mean(padded.reshape(count, frame) ** 2, axis=1) + 1e-30), frame / sr


def crossing(env: np.ndarray, start: int, stop: int, threshold: float, step: float):
    hit = np.flatnonzero(env[start:stop] >= threshold)
    if not len(hit):
        return None
    index = start + int(hit[0])
    if index == 0 or env[index] <= env[index - 1]:
        return index * step
    fraction = float((threshold - env[index - 1]) / (env[index] - env[index - 1]))
    return (index - 1 + min(1.0, max(0.0, fraction))) * step


def peak_in_band(freqs: np.ndarray, spectrum: np.ndarray, centre: float, tolerance: float):
    lo = max(1, int(np.searchsorted(freqs, max(0.0, centre - tolerance), side="left")))
    hi = min(len(spectrum) - 1, int(np.searchsorted(freqs, centre + tolerance, side="right")))
    if hi <= lo:
        return None
    idx = lo + int(np.argmax(spectrum[lo:hi]))
    y0, y1, y2 = [math.log(max(float(spectrum[j]), 1e-30)) for j in (idx - 1, idx, idx + 1)]
    den = y0 - 2.0 * y1 + y2
    offset = 0.0 if abs(den) < 1e-15 else 0.5 * (y0 - y2) / den
    offset = float(np.clip(offset, -0.5, 0.5))
    resolution = float(freqs[1] - freqs[0])
    return (idx + offset) * resolution, float(spectrum[idx]), idx


def local_two_peak_spread(freqs, spectrum, centre, tolerance):
    peak = peak_in_band(freqs, spectrum, centre, tolerance)
    if peak is None:
        return 0.0
    frequency, magnitude, index = peak
    lo = max(2, int(np.searchsorted(freqs, centre - tolerance, side="left")))
    hi = min(len(spectrum) - 2, int(np.searchsorted(freqs, centre + tolerance, side="right")))
    candidates = []
    for i in range(lo + 1, hi):
        if i == index or spectrum[i] < magnitude * 0.08:
            continue
        if spectrum[i] >= spectrum[i - 1] and spectrum[i] > spectrum[i + 1]:
            if abs(i - index) >= 2:
                candidates.append(i)
    if not candidates:
        return 0.0
    second = max(candidates, key=lambda i: float(spectrum[i]))
    if spectrum[second] < magnitude * 0.12:
        return 0.0
    other_hz = float(freqs[second])
    return abs(1200.0 * math.log2(max(other_hz, 1e-6) / max(frequency, 1e-6)))


def fft_profile(x: np.ndarray, sr: int, start_s: float, duration_s: float):
    start = max(0, min(len(x), int(start_s * sr)))
    stop = min(len(x), int((start_s + duration_s) * sr))
    segment = np.array(x[start:stop], dtype=np.float64, copy=True)
    if len(segment) < int(0.12 * sr):
        return None
    segment -= float(np.mean(segment))
    segment *= np.hanning(len(segment))
    nfft = 1 << int(math.ceil(math.log2(max(2, len(segment)))))
    spectrum = np.abs(np.fft.rfft(segment, n=nfft))
    freqs = np.fft.rfftfreq(nfft, 1.0 / sr)
    return freqs, spectrum


def decay_tau(times, values, fallback):
    pairs = [(float(t), float(v)) for t, v in zip(times, values)
             if v is not None and math.isfinite(float(v)) and v > 1e-9]
    if len(pairs) < 2:
        return fallback
    x = np.asarray([p[0] for p in pairs], dtype=np.float64)
    y = 20.0 * np.log10(np.maximum([p[1] for p in pairs], 1e-12))
    slope = float(np.polyfit(x, y, 1)[0])
    if slope >= -0.5 or not math.isfinite(slope):
        return fallback
    return float(np.clip(-8.685889638 / slope, 0.035, 8.0))


def analyze_wav(name: str, payload: bytes):
    midi, layer = parse_filename(name)
    info = sf.info(io.BytesIO(payload))
    if info.samplerate != 48000 or info.subtype != "PCM_24" or info.channels != 2:
        raise ValueError(
            f"{name}: expected 48kHz PCM_24 stereo, got "
            f"{info.samplerate}Hz {info.subtype} {info.channels}ch"
        )
    audio, sr = sf.read(io.BytesIO(payload), dtype="float32", always_2d=True)
    audio = np.asarray(audio, dtype=np.float64)
    left, right = audio[:, 0], audio[:, 1]
    mono = 0.5 * (left + right)
    sample_rms = rms(mono)
    if not sample_rms > 1e-7:
        raise ValueError(f"{name}: silent or near-silent source")
    env, step = frame_envelope(mono, sr)
    env_peak = float(np.max(env))
    active = np.flatnonzero(env >= max(env_peak * 0.0018, 1e-8))
    onset_index = int(active[0]) if len(active) else 0
    peak_index = int(np.argmax(env))
    onset_s = onset_index * step
    peak_level = float(env[peak_index])
    start_attack = min(len(env), onset_index + int(0.25 / step))
    t10 = crossing(env, onset_index, start_attack, peak_level * 0.10, step)
    t90 = crossing(env, onset_index, start_attack, peak_level * 0.90, step)
    attack = float(np.clip((t90 - t10) if t10 is not None and t90 is not None else 0.028,
                           0.006, 0.12))

    env_times = (np.arange(len(env)) + 0.5) * step
    env_db = 20.0 * np.log10(np.maximum(env, 1e-12))
    decay_mask = ((env_times >= peak_index * step + 0.20) &
                  (env_times <= min(len(mono) / sr - 0.04, peak_index * step + 3.0)) &
                  (env_db >= env_db[peak_index] - 55.0))
    decay_t20 = 3.0
    if int(np.count_nonzero(decay_mask)) >= 12:
        slope = float(np.polyfit(env_times[decay_mask], env_db[decay_mask], 1)[0])
        if slope < -0.05:
            decay_t20 = float(np.clip(-20.0 / slope, 0.15, 18.0))

    f0_expected = expected_frequency(midi)
    stable_start = onset_s + max(0.09, min(0.16, attack * 1.6))
    stable = fft_profile(mono, sr, stable_start, min(1.25, len(mono) / sr - stable_start))
    if stable is None:
        stable = fft_profile(mono, sr, max(0.0, len(mono) / sr - 0.3), 0.25)
    if stable is None:
        raise ValueError(f"{name}: too little usable audio")
    freqs, spectrum = stable
    fundamental = peak_in_band(freqs, spectrum, f0_expected, max(4.0, f0_expected * 0.07))
    if fundamental is None or fundamental[1] < 1e-10:
        raise ValueError(f"{name}: fundamental not detected")
    f0, fundamental_amp, _ = fundamental
    lp = fft_profile(left, sr, stable_start, min(1.25, len(left) / sr - stable_start))
    rp = fft_profile(right, sr, stable_start, min(1.25, len(right) / sr - stable_start))
    partials = []
    b_values = []
    raw_amps = []
    for h in range(1, PARTIAL_COUNT + 1):
        target = h * f0
        if target >= sr * 0.47:
            break
        tolerance = max(5.0, target * 0.035)
        peak = peak_in_band(freqs, spectrum, target, tolerance)
        if peak is None:
            partials.append(None)
            raw_amps.append(0.0)
            continue
        phz, amp, _ = peak
        if amp < fundamental_amp * 0.00025:
            partials.append(None)
            raw_amps.append(0.0)
            continue
        ratio = float(phz / max(1e-6, h * f0))
        if h >= 2:
            ratio2 = ratio * ratio
            den = h * h - ratio2
            candidate = (ratio2 - 1.0) / den if abs(den) > 1e-9 else -1.0
            if 0.0 <= candidate <= 0.03:
                b_values.append(candidate)
        # Stereo balance is measured at the same partial frequency.
        if lp is not None and rp is not None:
            lpk = peak_in_band(lp[0], lp[1], phz, tolerance)
            rpk = peak_in_band(rp[0], rp[1], phz, tolerance)
            la = lpk[1] if lpk else 0.0
            ra = rpk[1] if rpk else 0.0
            balance = (ra - la) / max(ra + la, 1e-15)
        else:
            balance = 0.0
        beat_cents = local_two_peak_spread(freqs, spectrum, phz, tolerance)
        partials.append({
            "ratio": ratio,
            "raw": float(amp / max(fundamental_amp, 1e-30)),
            "beat": float(np.clip(beat_cents, 0.0, 8.0)),
            "balance": float(np.clip(balance, -0.75, 0.75)),
        })
        raw_amps.append(float(amp / max(fundamental_amp, 1e-30)))

    if len(partials) < PARTIAL_COUNT:
        missing = PARTIAL_COUNT - len(partials)
        partials.extend([None] * missing)
        raw_amps.extend([0.0] * missing)

    B = float(statistics.median(b_values)) if b_values else 0.0002

    # Track each partial at several points after the attack. The early and late
    # fits become separate decay constants for the additive oscillator pairs.
    track_times = (0.10, 0.22, 0.42, 0.75, 1.20, 1.80, 2.60)
    tracks = [[] for _ in range(PARTIAL_COUNT)]
    for relative_t in track_times:
        profile = fft_profile(mono, sr, onset_s + relative_t, 0.22)
        if profile is None:
            continue
        tf, ts = profile
        for h in range(1, PARTIAL_COUNT + 1):
            p = partials[h - 1]
            if p is None:
                tracks[h - 1].append(None)
                continue
            center = (h * f0) * p["ratio"]
            found = peak_in_band(tf, ts, center, max(4.0, center * 0.025))
            tracks[h - 1].append(found[1] if found is not None else None)

    # Noise-band proportions use the residual after removing measured partials.
    noise = []
    power = spectrum * spectrum
    residual = spectrum.copy()
    for h, item in enumerate(partials, start=1):
        if item is None:
            continue
        partial_hz = h * f0 * item["ratio"]
        mask = np.abs(freqs - partial_hz) <= max(3.0, partial_hz * 0.006)
        residual[mask] = 0.0
    residual_power = float(np.sum(residual * residual)) + 1e-30
    for lo, hi in zip(NOISE_EDGES[:-1], NOISE_EDGES[1:]):
        mask = (freqs >= lo) & (freqs < min(hi, sr * 0.5))
        noise.append(float(np.sqrt(np.sum(residual[mask] ** 2) / residual_power)))
    body_profile = None
    if 48 <= midi <= 84 and layer == 3:
        body_profile = {
            "freqs": freqs.astype(np.float32).tolist(),
            "residual": (residual / max(float(np.max(residual)), 1e-15)).astype(np.float32).tolist(),
        }

    return {
        "midi": midi, "layer": layer, "sha256": hashlib.sha256(payload).hexdigest(),
        "sample_rms": sample_rms, "pitch_cents": 1200.0 * math.log2(f0 / f0_expected),
        "inharmonicity": B, "attack": attack, "decay_t20": decay_t20,
        "partials": partials, "raw_amps": raw_amps, "tracks": tracks,
        "track_times": track_times, "noise": noise, "body_profile": body_profile,
    }


def fmt(value: float) -> str:
    x = float(value)
    if not math.isfinite(x) or abs(x) < 1e-30:
        x = 0.0
    text = f"{x:.8g}"
    if "." not in text and "e" not in text.lower():
        text += ".0"
    return text + "f"


def create_header(measurements, output: Path, archive_name: str):
    if len(measurements) != 352:
        raise ValueError(f"expected 352 samples, got {len(measurements)}")
    keyed = {(m["midi"], m["layer"]): m for m in measurements}
    expected = {(n, layer) for n in EXPECTED_KEYS for layer in LAYERS}
    if set(keyed) != expected:
        raise ValueError(f"missing/extra key-layer pairs: missing={len(expected-set(keyed))}, extra={len(set(keyed)-expected)}")
    reference_rms = float(np.median([m["sample_rms"] for m in measurements]))
    if not reference_rms > 0:
        raise ValueError("invalid global reference RMS")

    lines = [
        "#pragma once",
        "// Generated from Meta Piano v1.0.1 full-quality 24-bit / 48 kHz WAV masters.",
        "// Source license: CC0-1.0. Do not edit this generated file by hand.",
        f"// Source archive: {archive_name}",
        "#include <cstddef>",
        "namespace fmvst { namespace pianodata {",
        "inline constexpr int kKeys = 88;",
        "inline constexpr int kLayers = 4;",
        f"inline constexpr int kPartials = {PARTIAL_COUNT};",
        "inline constexpr int kNoiseBands = 8;",
        "inline constexpr int kBodyModes = 10;",
        "inline constexpr int kMidi[kKeys] = { " + ", ".join(str(n) for n in EXPECTED_KEYS) + " };",
        "inline constexpr int kVelocity[kLayers] = { 16, 48, 80, 112 };",
        "inline constexpr float kNoiseHz[kNoiseBands + 1] = { " + ", ".join(fmt(v) for v in NOISE_EDGES) + " };",
        "struct Partial { float ratio, a1, a2, t1, t2, beat, balance; };",
        "struct Note { float cents, inharmonicity, attack, releaseT20, rms; float noise[kNoiseBands]; Partial partial[kPartials]; };",
    ]

    body_freqs = list(BODY_FALLBACK)
    body_tau = [0.22] * 10
    profiles = [m["body_profile"] for m in measurements if m.get("body_profile")]
    if profiles:
        reference_freqs = np.asarray(profiles[0]["freqs"], dtype=np.float64)
        aligned = []
        for profile in profiles:
            freqs = np.asarray(profile["freqs"], dtype=np.float64)
            residual = np.asarray(profile["residual"], dtype=np.float64)
            if len(freqs) == len(reference_freqs) and np.allclose(freqs, reference_freqs):
                aligned.append(residual)
        if aligned:
            aggregate = np.median(np.vstack(aligned), axis=0)
            lo = int(np.searchsorted(reference_freqs, 45.0))
            hi = int(np.searchsorted(reference_freqs, 1800.0))
            candidates = []
            for idx in range(max(lo + 1, 1), min(hi - 1, len(aggregate) - 1)):
                if aggregate[idx] >= aggregate[idx - 1] and aggregate[idx] > aggregate[idx + 1]:
                    candidates.append(idx)
            candidates.sort(key=lambda idx: float(aggregate[idx]), reverse=True)
            chosen = []
            for idx in candidates:
                hz = float(reference_freqs[idx])
                if all(abs(hz - old) >= 24.0 for old in chosen):
                    chosen.append(hz)
                if len(chosen) == 10:
                    break
            if chosen:
                chosen.sort()
                body_freqs = chosen[:10]
                while len(body_freqs) < 10:
                    body_freqs.append(float(BODY_FALLBACK[len(body_freqs)]))
    mid_decay = [m["decay_t20"] for m in measurements if 40 <= m["midi"] <= 84]
    median_t20 = float(np.median(mid_decay)) if mid_decay else 2.5
    body_base_tau = float(np.clip(median_t20 * 0.11, 0.08, 0.42))
    body_tau = [float(np.clip(body_base_tau * (1.0 - 0.035 * i), 0.06, 0.45)) for i in range(10)]

    lines.append("inline constexpr float kBodyHz[kBodyModes] = { " + ", ".join(fmt(v) for v in body_freqs) + " };")
    lines.append("inline constexpr float kBodyTau[kBodyModes] = { " + ", ".join(fmt(v) for v in body_tau) + " };")
    lines.append("inline constexpr Note kNotes[kKeys][kLayers] = {")
    for midi in EXPECTED_KEYS:
        lines.append("  {")
        for layer in LAYERS:
            m = keyed[(midi, layer)]
            level_scale = (m["sample_rms"] / reference_rms) * 0.46
            lines.append("    {")
            scalars = [
                fmt(m["pitch_cents"]), fmt(m["inharmonicity"]),
                fmt(m["attack"]), fmt(m["decay_t20"]), fmt(m["sample_rms"]),
            ]
            lines.append("      " + ", ".join(scalars) + ",")
            noise = [min(0.05, x * level_scale * 0.025) for x in m["noise"]]
            lines.append("      { " + ", ".join(fmt(x) for x in noise) + " },")
            lines.append("      {")
            for index in range(PARTIAL_COUNT):
                p = m["partials"][index]
                if p is None:
                    lines.append("        { 1.0f, 0.0f, 0.0f, 1.0f, 2.0f, 0.0f, 0.0f },")
                    continue
                track = m["tracks"][index]
                times = m["track_times"][:len(track)]
                early = [(t, a) for t, a in zip(times, track) if a is not None and t <= 0.75]
                late = [(t, a) for t, a in zip(times, track) if a is not None and t >= 0.42]
                tau_fast = decay_tau([x[0] for x in early], [x[1] for x in early], 0.55)
                tau_slow = decay_tau([x[0] for x in late], [x[1] for x in late], 1.25)
                tau_fast = min(tau_fast, tau_slow * 1.8)
                raw_amp = p["raw"] * level_scale
                a1 = raw_amp * 0.68
                a2 = raw_amp * 0.32
                values = [
                    p["ratio"], a1, a2, tau_fast, tau_slow,
                    p["beat"], p["balance"],
                ]
                lines.append("        { " + ", ".join(fmt(x) for x in values) + " },")
            lines.append("      }")
            lines.append("    },")
        lines.append("  },")
    lines += ["};", "} } // namespace fmvst::pianodata", ""]
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines), encoding="utf-8")
    return {
        "samples": len(measurements), "reference_rms": reference_rms,
        "body_modes_hz": body_freqs, "output_bytes": output.stat().st_size,
        "sha256": hashlib.sha256(output.read_bytes()).hexdigest(),
    }


def find_release_archive(path: Path) -> Path:
    api = f"https://api.github.com/repos/{RELEASE_REPO}/releases/tags/{RELEASE_TAG}"
    request = urllib.request.Request(api, headers={
        "Accept": "application/vnd.github+json",
        "User-Agent": "op1-meta-piano-data-generator",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    with urllib.request.urlopen(request, timeout=60) as response:
        release = json.loads(response.read().decode("utf-8"))
    assets = release.get("assets", [])
    matches = [asset for asset in assets
               if ASSET_HINT in asset.get("name", "").lower()
               and asset.get("name", "").lower().endswith(".zip")]
    if not matches:
        raise RuntimeError(f"no WAV release asset matching {ASSET_HINT!r} found in {RELEASE_TAG}")
    asset = matches[0]
    path.parent.mkdir(parents=True, exist_ok=True)
    request = urllib.request.Request(asset["browser_download_url"], headers={
        "User-Agent": "op1-meta-piano-data-generator",
    })
    with urllib.request.urlopen(request, timeout=120) as response, path.open("wb") as stream:
        while True:
            block = response.read(1024 * 1024)
            if not block:
                break
            stream.write(block)
    return path


def verify_checksums(zf: zipfile.ZipFile):
    try:
        sums_text = zf.read("SHA256SUMS").decode("utf-8")
    except KeyError:
        return
    expected = {}
    for line in sums_text.splitlines():
        parts = line.strip().split()
        if len(parts) == 2:
            expected[parts[1].lstrip("*")] = parts[0].lower()
    for name in zf.namelist():
        base = Path(name).name
        if base not in expected or not base.lower().endswith(".wav"):
            continue
        if hashlib.sha256(zf.read(name)).hexdigest().lower() != expected[base]:
            raise ValueError(f"SHA256 mismatch for {base}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", type=Path, help="Meta Piano full-quality WAV release ZIP")
    parser.add_argument("--download", action="store_true", help="download the pinned Meta Piano WAV release")
    parser.add_argument("--cache", type=Path, default=Path(".cache/meta-piano-wav.zip"))
    parser.add_argument("--output", type=Path, required=True, help="generated MetaPianoData.h path")
    parser.add_argument("--report", type=Path, help="optional JSON provenance report")
    args = parser.parse_args()
    archive = args.input
    if args.download:
        if not args.cache.exists() or args.cache.stat().st_size == 0:
            archive = find_release_archive(args.cache)
        else:
            archive = args.cache
    if archive is None or not archive.is_file():
        raise SystemExit("provide --input <WAV ZIP> or --download")
    measurements = []
    with zipfile.ZipFile(archive) as zf:
        verify_checksums(zf)
        wav_names = [name for name in zf.namelist() if name.lower().endswith(".wav")]
        for name in wav_names:
            measurements.append(analyze_wav(name, zf.read(name)))
    measurements.sort(key=lambda item: (item["midi"], item["layer"]))
    result = create_header(measurements, args.output, archive.name)
    result.update({
        "source_release": RELEASE_TAG,
        "source_archive": archive.name,
        "source_zip_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
        "sample_sha256": {f"{m['midi']}-{m['layer']}": m["sha256"] for m in measurements},
    })
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({k: v for k, v in result.items() if k != "sample_sha256"}, indent=2))
    print(f"Generated {args.output} from {len(measurements)} measured WAV files")


if __name__ == "__main__":
    main()
