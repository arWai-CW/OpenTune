# Real-vocal regression (opt-in)

The probe builds production OpenTune analysis, AUTO planning and vocoder code without
building the plugin or opening a DAW. It serves a fixed-mel, pure-HiFiGAN benchmark,
not the full application render/cache/splice path. The public smoke test uses no
private audio. Run the gate after each change on a private runner with the same
fixture bundle and CPU runtime. Never stage fixtures, model weights or reports.

## Linux build and run

Install a C++17 compiler, CMake 3.22+, FFmpeg, and JUCE's Linux build dependencies.
Use a local JUCE source checkout and ONNX Runtime CPU C++ headers and shared library
from matching releases (tested with ONNX Runtime 1.20.1).
Use the CPU SDK's library directory with its versioned loader symlinks. If using
the Python wheel's library, it may lack the `libonnxruntime.so.1` symlink named
in the library's SONAME.

```sh
T=Tests/RealVocalRegression
python3 -m venv "$HOME/.cache/opentune-regression-venv"
. "$HOME/.cache/opentune-regression-venv/bin/activate"
pip install -r "$T/requirements.txt"
python -B "$T/models.py"
cmake -S "$T" -B "$HOME/.cache/opentune-vocal-build" -DCMAKE_BUILD_TYPE=Release \
  -DJUCE_DIR=/path/to/JUCE -DORT_INCLUDE_DIR=/path/to/onnxruntime/include \
  -DORT_LIBRARY=/path/to/onnxruntime/lib/libonnxruntime.so \
  -DPython3_EXECUTABLE="$(command -v python)"
cmake --build "$HOME/.cache/opentune-vocal-build" -j3
ctest --test-dir "$HOME/.cache/opentune-vocal-build" --output-on-failure
```

The downloader verifies the pinned SHA-256 of each ONNX file, including the
extracted member of the HiFiGAN archive. By default it stores weights under
`$XDG_CACHE_HOME/opentune-regression/models` (or `~/.cache/opentune-regression/models`).
Use `--model-dir` on both scripts for a different path. The gate exits nonzero
on regressions, missing data, or fingerprint mismatch. `--output /private/run.json`
writes per-phrase and aggregate metrics; `--measure-only` explicitly skips the gate.

## Private data setup

Copy the synced metadata bundle to a private working directory **outside bot
memory and Git**. Fetch the auth-gated originals listed in its `sources.json`
with Devin's `download_attachment` tool. Put them in that directory under the
exact `filename` values (the tool may normalize spaces in the saved names).
Then point `OPENTUNE_REGRESSION_DATA` at the working directory:

```sh
export OPENTUNE_REGRESSION_DATA=/private/path/to/fixture-bundle
python -B "$T/prepare_audio.py"
OPENBLAS_NUM_THREADS=1 python -B "$T/scoring.py" \
  --probe "$HOME/.cache/opentune-vocal-build/vocal_probe"
```

Set `OPENTUNE_REGRESSION_VOCODER_TIMBRE=1` for a candidate run using the
shipping vocoder timbre post-process on both renders. Leave it unset for
pure-vocoder comparisons and when recording a pure-vocoder baseline. This
opt-in uses the same DSP as the product, but does not exercise chunk routing,
splice crossfades, or per-note EQ.

Preparation verifies each original SHA-256, converts the WAVs to lossless FLAC
at their original sample rates and copies the MP3 byte for byte. It verifies all
prepared hashes against `reference.json` before writing `audio/`; it does not
rebuild the reference or baseline. Use FFmpeg 4.4.2 if another version emits
different FLAC bytes for the existing baseline. Use `--downloads /private/dir`
if the originals live separately. Only sync the metadata, not the originals
or generated `audio/`.

- `sources.json`: schema 1, `sources` entries with the private attachment `url`,
  original `filename`, original `sha256`, and target `fixture` basename.
- `manifest.json`: schema 1, `referenceAudio` basename, and `phrases` with unique
  alphanumeric `id`, raw `take` basename, `start` and `end` in raw seconds,
  and `mixOffsetMs` (added to the raw timestamp to read Melodyne).
  Optional `diagnostic: true` excludes uncertain/overlapping sources from gates
  but retains their per-phrase metrics.
- `reference.json`: run `scoring.py --prepare-reference` to create it once.
  F0 uses independent pYIN (24 kHz, 10 ms hop, 1024 samples, 70–1000 Hz,
  unvoiced = 0). Notes are **audio-derived proxies, not Melodyne edit data**:
  five-frame median filtering then nearest semitone, bridging up to two
  intervening frames bracketed by the same label, and keeping runs ≥70 ms.
  Reported pitch is the median of the voiced estimates in the run.
- `baseline.json`: use `scoring.py --probe ... --record-baseline` on the
  intended base revision. It runs the benchmark twice and sets the aggregate
  gate from the worse of the two values plus measured variation and slack. Re-record only
  after reviewing intentional changes. The gate fingerprints the manifest, audio,
  reference data, evaluator schema, librosa version and models. Keep other build
  and runtime versions constant across comparisons.

Choose phrase spans once, on clean regions where a raw take matches the mix;
check onset-correlation peaks, competing lags and possible overlap with other
takes. A fixed per-phrase lag cannot remove local Melodyne timing edits.
Allow up to 400 ms real input context on either side (less at the start of a
file); score only the declared span. The C++ probe extracts FCPE with production
defaults and frame energy, generates initial notes, applies the AUTO planner
with default parameters, chromatic snap and A4=440 Hz, and synthesizes from the
same mel using both the corrected and original F0.

## Metrics and gates

- One-to-one note F1 uses ≤50 ms onset error and ≤50 cents pitch error,
  with and without an offset tolerance of max(50 ms, 20% reference duration).
  Notes intersecting the scored interval are clipped; fragments shorter than 30 ms
  are ignored. Split/merge counts are separate topology diagnostics: overlap
  with at least two other notes by ≥25 ms and ≥half the shorter note.
- Independently re-estimate F0 on dry and on both renders; compare each to
  Melodyne on jointly voiced frames (median and p95 absolute cents), alongside
  voiced F1 and jointly voiced coverage. The dry-vs-Melodyne row shows how far the
  source was from the target before tuning.
- Timbre is RMS distance in 12 non-DC orthonormal log-mel cepstral coefficients,
  on Melodyne-voiced frames. Dropping DC removes overall log gain. Distances
  compare the corrected and unchanged-F0 vocoder passes against both Melodyne
  and dry; dry-vs-Melodyne gives context. This is a timbre proxy, also sensitive to
  pitch, remaining alignment error, overlapping takes and MP3 encoding.
- Gates use pooled frames and micro-averaged note counts. Tolerances are the
  larger of 3× measured repeat delta and floors of .01 F1, 2 cents and .02
  cepstral units; split/merge counts have no extra slack. A low baseline is not
  Melodyne parity. An aggregate pass does not establish that every phrase improved.
