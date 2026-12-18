import argparse
import csv
import json
import os
from pathlib import Path
import subprocess
import tempfile

import librosa
import numpy as np
from scipy.fft import dct
from scipy.ndimage import median_filter
from scipy.optimize import linear_sum_assignment
from scipy.signal import resample_poly

from models import CACHE, sha256, verify


SOURCE_SR = 48000
RENDER_SR = 44100
METRIC_SR = 24000
HOP = 240
STEP = HOP / METRIC_SR
PAD = 0.4
SCHEMA = 1
TIME_EPSILON = 1e-9


def read_json(path):
    return json.loads(path.read_text())


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n")


def decode(path):
    return np.frombuffer(subprocess.check_output([
        "ffmpeg", "-nostdin", "-v", "error", "-i", str(path),
        "-ac", "1", "-ar", str(SOURCE_SR), "-f", "f32le", "pipe:1",
    ]), dtype="<f4")


def phrase_audio(raw, mix, start, end, offset):
    pad_left = min(PAD, start, start + offset)
    if pad_left < 0 or end <= start:
        raise ValueError("Invalid phrase bounds")
    raw_first = round((start - pad_left) * SOURCE_SR)
    mix_first = round((start - pad_left + offset) * SOURCE_SR)
    scored_end = pad_left + end - start
    available = min(len(raw) - raw_first, len(mix) - mix_first)
    if available < round(scored_end * SOURCE_SR):
        raise ValueError("Scored phrase is outside the source")
    size = min(available, round((scored_end + PAD) * SOURCE_SR))
    return raw[raw_first:raw_first + size], mix[mix_first:mix_first + size], pad_left, scored_end


def to_metric_rate(pcm, sr):
    return resample_poly(pcm, 1, 2) if sr == SOURCE_SR else resample_poly(pcm, 80, 147)


def estimate_f0(signal):
    hz, voiced, _ = librosa.pyin(signal, sr=METRIC_SR, hop_length=HOP, frame_length=1024,
                                  fmin=70, fmax=1000, fill_na=0)
    return np.where(voiced, hz, 0)


def runs(values):
    breaks = np.r_[0, np.flatnonzero(np.diff(values)) + 1, len(values)]
    return zip(breaks[:-1], breaks[1:])


def proxy_notes(hz):
    # Stabilize the continuous pitch before quantizing. Preserve the voicing
    # mask except for one-frame dropouts bracketed by the same note.
    midi = np.where(hz > 0, librosa.hz_to_midi(np.maximum(hz, 1)), -100)
    pitch = np.where(hz > 0, np.rint(median_filter(midi, 5, mode="nearest")), -100)
    for first, last in list(runs(pitch)):
        if first > 0 and last < len(pitch) and last - first <= 2 and pitch[first - 1] == pitch[last]:
            pitch[first:last] = pitch[last]
    result = []
    for first, last in runs(pitch):
        values = hz[first:last]
        if pitch[first] > 0 and last - first >= 7 and np.any(values > 0):
            result.append((first * STEP, last * STEP, float(np.median(values[values > 0]))))
    return result


def notes_in_span(notes, begin, end):
    return [(max(a, begin), min(b, end), hz) for a, b, hz in notes
            if min(b, end) - max(a, begin) >= 0.030 - TIME_EPSILON]


def note_counts(ref, est, offset_mode=True):
    # Maximize cardinality first, then minimize boundary/pitch error.
    ref, est = np.asarray(ref).reshape(-1, 3), np.asarray(est).reshape(-1, 3)
    a, b, hz = ref.T[:, :, None]
    c, d, hz2 = est.T[:, None, :]
    onset, offset = abs(a - c), abs(b - d)
    cents = abs(1200 * np.log2(hz / hz2))
    allowed = (onset <= 0.050 + 1e-9) & (cents <= 50)
    if offset_mode:
        allowed &= offset <= np.maximum(0.050, 0.20 * (b - a)) + 1e-9
    r, s = linear_sum_assignment(np.where(allowed, (onset + offset + cents / 1000) /
                                          (10 * (len(ref) + len(est) + 1)), 1.))
    overlap_duration = np.minimum(b, d) - np.maximum(a, c)
    overlap = overlap_duration + TIME_EPSILON >= np.maximum(.025, .5 * np.minimum(b - a, d - c))
    return (int(allowed[r, s].sum()), len(ref), len(est),
            int((overlap.sum(axis=1) > 1).sum()), int((overlap.sum(axis=0) > 1).sum()))


def f1(matched, ref, est):
    return 2 * matched / (ref + est) if ref + est else 1.0


def pitch_stats(ref, est):
    valid = (ref > 0) & (est > 0)
    return abs(1200 * np.log2(est[valid] / ref[valid])), int((ref > 0).sum()), int((est > 0).sum())


def cepstrum(pcm):
    mel = librosa.feature.melspectrogram(y=pcm, sr=METRIC_SR, n_fft=1024, hop_length=HOP,
                                        n_mels=64, fmin=90, fmax=10000)
    log_mel = np.log(np.maximum(mel, 1e-10))
    return dct(log_mel, axis=0, norm="ortho")[1:13].T


def distance(a, b, mask):
    return np.linalg.norm(a[mask] - b[mask], axis=1) / np.sqrt(a.shape[1])


def summarize(rows, *, require_coverage=True):
    counts = np.array([row["note"] for row in rows]).sum(axis=0)
    onset_tp = sum(row["onset"] for row in rows)
    result = dict(note_f1=f1(*counts[:3]), onset_f1=f1(onset_tp, *counts[1:3]),
                  matches=int(counts[0]), reference_notes=int(counts[1]), estimated_notes=int(counts[2]),
                  splits=int(counts[3]), merges=int(counts[4]))
    for kind in ("raw", "tuned", "original"):
        stats = [row[kind] for row in rows]
        jointly_voiced = np.concatenate([s[0] for s in stats])
        if require_coverage and not len(jointly_voiced):
            raise ValueError(f"No jointly voiced frames for {kind}")
        for label, q in (("median", .5), ("p95", .95)):
            result[f"{kind}_cents_{label}"] = float(np.quantile(jointly_voiced, q)) if len(jointly_voiced) else None
        result[f"{kind}_voiced_f1"] = f1(len(jointly_voiced), sum(s[1] for s in stats), sum(s[2] for s in stats))
        result[f"{kind}_joint_frames"] = len(jointly_voiced)
    for kind in ("raw_mix", "tuned_mix", "tuned_raw", "original_mix", "original_raw"):
        distances = np.concatenate([row[kind] for row in rows])
        result[f"{kind}_timbre"] = float(np.mean(distances)) if len(distances) else None
    return result


def load_data(data):
    manifest = read_json(data / "manifest.json")
    if manifest["schema"] != SCHEMA:
        raise ValueError("Unsupported manifest schema")
    phrases = manifest["phrases"]
    ids = [p["id"] for p in phrases]
    if not ids or len(ids) != len(set(ids)) or any(not x.isalnum() for x in ids):
        raise ValueError("Phrase IDs must be non-empty, unique and alphanumeric")
    names = {manifest["referenceAudio"], *(p["take"] for p in phrases)}
    if any(Path(name).name != name for name in names):
        raise ValueError("Audio names must be filenames under audio/")
    files = {name: data / "audio" / name for name in sorted(names)}
    hashes = {name: sha256(path) for name, path in files.items()}
    return manifest, files, {"manifest": sha256(data / "manifest.json"), "audio": hashes}


def measure(args, manifest, files, identity):
    phrases = manifest["phrases"]
    pcm = {name: decode(path) for name, path in files.items()}
    ref_path = args.data / "reference.json"
    ref_identity = dict(identity, schema=SCHEMA, librosa=librosa.__version__)
    reference = {} if args.prepare_reference else read_json(ref_path)
    if not args.prepare_reference and reference["identity"] != ref_identity:
        raise ValueError("Reference is stale; review fixture changes and use --prepare-reference")
    ref_phrases = {} if args.prepare_reference else reference["phrases"]
    with tempfile.TemporaryDirectory(prefix="measurement-", dir=CACHE) as work:
        work = Path(work)
        cmd = [str(args.probe), str(args.model_dir / "fcpe.onnx"), str(args.model_dir / "hifigan.onnx")]
        audio = {}
        for p in phrases:
            pid, start, end = p["id"], p["start"], p["end"]
            raw, mix, begin, scored_end = phrase_audio(
                pcm[p["take"]], pcm[manifest["referenceAudio"]], start, end, p["mixOffsetMs"] / 1000)
            if args.prepare_reference:
                hz = estimate_f0(to_metric_rate(mix, SOURCE_SR))
                ref_phrases[pid] = {"f0Hz": hz.tolist(), "notes": proxy_notes(hz)}
            if args.probe:
                path = work / f"{pid}.f32"
                raw.tofile(path)
                cmd.extend([str(path), str(work / pid)])
                audio[pid] = raw, mix, begin, scored_end
        if args.prepare_reference:
            write_json(ref_path, {"identity": ref_identity, "hopSeconds": STEP, "phrases": ref_phrases})
            print(f"Wrote reference.json: {len(phrases)} pYIN phrases")
        if not args.probe:
            return None
        subprocess.run(cmd, check=True)
        rows = {}
        for pid, (raw, mix, begin, end) in audio.items():
            signals = {name: to_metric_rate(pcm, SOURCE_SR) for name, pcm in (("raw", raw), ("mix", mix))}
            for name in ("tuned", "original"):
                render = np.fromfile(work / pid / f"{name}.f32", dtype="<f4")
                signals[name] = to_metric_rate(render, RENDER_SR)[:len(signals["raw"])]
            time = np.arange(len(ref_phrases[pid]["f0Hz"])) * STEP
            span = (time >= begin - 1e-9) & (time < end - 1e-9)
            ref_hz = np.asarray(ref_phrases[pid]["f0Hz"])
            rnotes = notes_in_span(ref_phrases[pid]["notes"], begin, end)
            with (work / pid / "notes.csv").open() as f:
                notes = [(float(r["start"]), float(r["end"]), float(r["hz"])) for r in csv.DictReader(f)]
            enotes = notes_in_span(notes, begin, end)
            row = {"note": note_counts(rnotes, enotes), "onset": note_counts(rnotes, enotes, False)[0]}
            for name in ("raw", "tuned", "original"):
                row[name] = pitch_stats(ref_hz[span], estimate_f0(signals[name])[span])
            cep = {name: cepstrum(s) for name, s in signals.items()}
            voiced = span & (ref_hz > 0)
            for name in ("raw_mix", "tuned_mix", "tuned_raw", "original_mix", "original_raw"):
                a, b = name.split("_")
                row[name] = distance(cep[a], cep[b], voiced)
            rows[pid] = row
    return {
        "identity": dict(ref_identity, reference=sha256(ref_path), models=verify(args.model_dir)),
        "aggregate": summarize([rows[p["id"]] for p in phrases if not p.get("diagnostic", False)]),
        "phrases": {pid: summarize([r], require_coverage=False) for pid, r in rows.items()},
    }


def gates(baseline_run, repeat):
    if baseline_run["identity"] != repeat["identity"]:
        raise ValueError("Baseline repeats used different fixtures or models")
    result = {}
    for key, value in baseline_run["aggregate"].items():
        if key in ("note_f1", "onset_f1", "tuned_voiced_f1", "original_voiced_f1"):
            direction, floor = "min", 0.01
        elif key in ("splits", "merges"):
            direction, floor = "max", 0
        elif key.startswith(("tuned_", "original_")) and ("cents" in key or "timbre" in key):
            direction, floor = "max", 2 if "cents" in key else 0.02
        else:
            continue
        other = repeat["aggregate"][key]
        tolerance = max(floor, 3 * abs(value - other))
        limit = min(value, other) - tolerance if direction == "min" else max(value, other) + tolerance
        result[key] = {"direction": direction, "limit": limit, "tolerance": tolerance,
                       "observedRepeatDelta": abs(value - other)}
    return result


def regressions(baseline, candidate):
    if baseline["identity"] != candidate["identity"]:
        raise ValueError("Baseline does not match fixtures, evaluator version, or model hashes")
    failures = []
    for key, rule in baseline["gates"].items():
        value = candidate["aggregate"][key]
        limit = rule["limit"]
        if (rule["direction"] == "min" and value < limit) or (rule["direction"] == "max" and value > limit):
            failures.append(f"{key}: {value:.4f} violates {rule['direction']} {limit:.4f}")
    return failures


def main():
    parser = argparse.ArgumentParser()
    data = os.environ.get("OPENTUNE_REGRESSION_DATA")
    parser.add_argument("--data", type=Path, default=Path(data) if data else None)
    parser.add_argument("--model-dir", type=Path, default=CACHE / "models")
    parser.add_argument("--probe", type=lambda x: Path(x).resolve())
    parser.add_argument("--prepare-reference", action="store_true")
    parser.add_argument("--record-baseline", action="store_true")
    parser.add_argument("--measure-only", action="store_true")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if not args.data or (not args.probe and not args.prepare_reference):
        parser.error("Set OPENTUNE_REGRESSION_DATA (or --data) and pass --probe or --prepare-reference")
    if args.record_baseline and not args.probe:
        parser.error("--record-baseline requires --probe")
    args.model_dir = args.model_dir.resolve()
    os.umask(0o077)
    CACHE.mkdir(parents=True, exist_ok=True)
    manifest, files, identity = load_data(args.data)
    if args.probe:
        verify(args.model_dir)
    run = measure(args, manifest, files, identity)
    if run is None:
        return 0
    if args.output:
        write_json(args.output, run)
    print(json.dumps(run["aggregate"], allow_nan=False))
    path = args.data / "baseline.json"
    if args.record_baseline:
        args.prepare_reference = False
        repeat = measure(args, manifest, files, identity)
        write_json(path, dict(run, repeat=repeat["aggregate"], gates=gates(run, repeat)))
        print(f"Wrote baseline.json: two runs, {len(run['phrases'])} phrases")
    elif not args.measure_only:
        failures = regressions(read_json(path), run)
        for failure in failures:
            print(f"REGRESSION: {failure}")
        if failures:
            return 1
        print(f"PASS: all aggregate regression gates ({len(run['phrases'])} phrases measured)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
