# OpenTune：用 Colab 微調多歌手 vocoder

**建議：用 Colab 的 CUDA GPU 訓練；M4 Mac mini 做資料整理、CPU export 和 OpenTune 試聽。** 目標是改善未見過歌手的音色，同時保留 pitch control。不要為每位歌手重訓，也不要用維護者的私有 regression gate 音檔訓練或上傳 Colab。以下是小規模試跑方案，不是已量度的訓練結果。

## 1. 先拿對權重

OpenTune 用 [OpenVPI PC-NSF-HiFiGAN 2025.02](https://github.com/openvpi/vocoders/releases/tag/pc-nsf-hifigan-44.1k-hop512-128bin-2025.02)。官方 `.oudep` 裡的 `pc_nsf_hifigan_44.1k_hop512_128bin_2025.02.onnx` 在 build 時被複製為 `models/hifigan.onnx`；`Source/Runtime/ProcessRenderRuntime.cpp` 從所選 models folder 載入它。已查驗實際 ONNX（SHA-256 `b297c0c790dbcfe6b2123d87cc20bf8718969f91ffa3170a198c8fb53686155d`）：

| 項目 | 必須維持 |
|---|---|
| Inputs | `mel` float32 `[1,T,128]`（**time-major**）；`f0` float32 `[1,T]`（Hz，每個 mel frame 一個值） |
| Output | `waveform` float32 `[1,T*512]`；只讓時間／樣本軸 dynamic，batch 固定 1 |
| Mel | 44,100 Hz、128 bins、hop 512、FFT/window 2048、periodic Hann、Slaney magnitude mel、40–16,000 Hz、natural log；不轉 dB、不做額外 normalization |
| F0/UV | ONNX **沒有**獨立 `uv` input。訓練用內插 F0；OpenTune 也會填部分 F0 gaps，保留部分 0 Hz。不要自行將所有 unvoiced frames 歸零或把 F0 轉成 cents |

注意：`process.py` 以 `1e-9` clamp mel 再取 log；OpenTune 的 mel floor 是 `1e-5`。兩邊大參數一致，但不是 bit-identical；第一輪保留原訓練 frontend，不要順手改 OpenTune。

**Training checkpoint 要用 [SingingVocoders v1.0.0 的 ZIP](https://github.com/openvpi/SingingVocoders/releases/tag/v1.0.0)**（約 377 MB 壓縮，裡面是帶 `state_dict` 的 `pc_nsf_hifigan_44.1k_hop512_128bin_2025.02.ckpt`）。**不是** vocoders 同名 ZIP 中只有 `generator` 的 `model.ckpt`。我比較過兩份 PyTorch 權重：293 個 generator tensors 完全相同；training 版另含 MSD 和 MPD 權重。

SingingVocoders **程式碼**是 MIT；這套**權重**依壓縮檔 `NOTICE.txt` 為 **CC BY-NC-SA 4.0**。不要把這份或衍生權重當成商用可分發模型。若分享，先確認訓練資料也允許；附 OpenVPI attribution、完整 acknowledgement、license 和修改說明，並遵守 ShareAlike。需要商用時先另取授權。

## 2. 多歌手資料：先小跑，按歌手留驗證集

- **VocalSet**：[官方資料記錄](https://doi.org/10.5281/zenodo.1193957)，CC BY 4.0，10.1 小時、20 位歌手、monophonic。很多是母音練習、音階與技巧；搭配有歌詞的乾聲，別只學母音。
- **M4Singer**：[下載](https://github.com/M4Singer/M4Singer)／[dataset license](https://github.com/M4Singer/M4Singer/blob/master/dataset_license.md)，多歌手普通話歌唱，CC BY-NC-SA 4.0，另有引用與使用責任條款。未下載檢查所有檔案；挑選實際無伴奏、無明顯殘響的 take。
- **自己的 take**：只用明確獲准做模型訓練的乾聲；要上 Colab 的錄音也須獲准上傳。原始 take 比 Melodyne render、伴奏分離 stem、混了 reverb／doubles 的音檔好。不要把某一位歌手的錄音重複補到大多數。
- **第一輪建議，不是硬下限**：先用約 **2–5 小時、8–12 位以上歌手**試流程；想擴大再試 **10 小時以上**。按歌手分割（至少留 2 位完整歌手做 validation），不要讓同一 take 的相鄰片段跨集合。另留幾段未見過的有歌詞乾聲做 A/B，不要用維護者的私有 regression gate 資料訓練。
- 用 mono、44.1 kHz、lossless WAV/FLAC；避免 clipping、長段純靜音、強降噪；保留自然呼吸、擦音、起音尾音。建議切成 2–8 秒，validation 特別避免超長 take。`process.py` 會遞迴找小寫 `.wav/.flac`、轉 mono、把高取樣率降到 44.1 kHz；低於 44.1 kHz 會拒收，別靠升頻補回已失去的細節。它預設用 Parselmouth（65–1100 Hz）、內插 UV，輸出 `audio/mel/f0/uv/pe` 到 `.npz`；檢查跳過的檔案與高低音的 F0 tracking。

## 3. Colab：逐格執行

**GPU：**先在 Runtime 選 GPU，用 `nvidia-smi` 確認實際 VRAM。上游 README 的參考是 **16 GB**（32 frames、batch 10、PC rate .4）及 **24 GB**（48 frames、batch 10、PC rate .5），不是 Colab 實測。16 GB 級的 T4 可先 **batch 4 / crop 32 / FP32** 冒煙測試；OOM 先降到 2；有 24 GB 以上也先用同設定做比較。不要為省 VRAM 關掉 `pc_aug`；不建議 BF16。GPU 供應不保證（[Colab FAQ](https://research.google.com/colaboratory/faq.html#gpu-availability)）。

**Cell 1 — Mount Drive。** 先放好 `MyDrive/vocoder-ft/dry/{train,valid}/`，其下可按歌手分目錄。

```python
from google.colab import drive
drive.mount("/content/drive")
```

**Cell 2 — 環境和官方 checkpoint。** 以下依 repo imports 配依賴；Colab 上未實跑。用 Colab 現成且互相匹配的 CUDA `torch/torchaudio`。若 `lightning` 在初始化時報 private API 錯誤，記下版本再處理（上游沒有 lockfile；這條命令固定 Lightning 2.5 系列作起點）。`pip freeze` 一併存檔。

```bash
%%bash
set -e
nvidia-smi
python -c 'import torch,torchaudio; print(torch.__version__,torchaudio.__version__); assert torch.cuda.is_available()'
python -m pip install 'lightning==2.5.0' click pyyaml librosa praat-parselmouth pyworld matplotlib tensorboard tqdm onnx onnxruntime
D=/content/drive/MyDrive/vocoder-ft
cd /content
test -d SingingVocoders || git clone https://github.com/openvpi/SingingVocoders.git
cd SingingVocoders
git checkout 5a0f0d9233adc66124dad7419fed03f3fb027d73
B=pc_nsf_hifigan_44.1k_hop512_128bin_2025.02
test -f "$D/$B.zip" || curl -fL "https://github.com/openvpi/SingingVocoders/releases/download/v1.0.0/$B.zip" -o "$D/$B.zip"
echo "636845f96066ab95c188c677713f4359ae53eae9669a7500d926c97174c3590c  $D/$B.zip" | sha256sum -c -
unzip -o "$D/$B.zip" "$B.ckpt" -d /content
python -m pip freeze > "$D/environment.txt"
```

**Cell 3 — 設定、preprocess、按歌手切 split。** 以下把 `configs/local_ft.yaml` 存在 repo root 下的 `configs/`。保留 `ft_hifigan.yaml` 的 FFT、mel、`mini_nsf`、`pc_aug: true`、`pc_aug_rate: 0.4`、`pc_aug_key: 12` 和 `noise_sigma: 0.0`。兩個 AdamW 的 LR 都是 `1e-5`；此版本 `configure_optimizers()` **沒有接上** YAML 的 warmup scheduler。第一輪保留有 pretrained 權重的 **MSD + MPD**（periods 3,5,7,11,17,23,37），不要切掉 discriminator；若要做短程 ablation，上游提及可用 `freezing_enabled: true`、`frozen_params: [discriminator.mpd]`，不保證省 VRAM。`use_stftloss: false` 是預設，仍有 mel loss。

```yaml
base_config: configs/ft_hifigan.yaml
finetune_ckpt_path: /content/pc_nsf_hifigan_44.1k_hop512_128bin_2025.02.ckpt
finetune_strict_shapes: true
data_input_path: [/content/dry/train, /content/dry/valid]
data_out_path: [/content/prepared/train, /content/prepared/valid]
DataIndexPath: /content/data-index
val_num: 0
pl_trainer_accelerator: gpu
pl_trainer_devices: 1
pl_trainer_strategy: {name: auto}
pl_trainer_precision: 32-true
batch_size: 4
crop_mel_frames: 32
ds_workers: 2
num_valid_plots: 2
```

以下將 Drive 的分割同步到 Colab 的本機暫存 `/content/dry/`；`--delete` 只清除暫存中已不在 Drive 的檔案，避免移動歌手後舊檔仍留在另一組。不要在這個暫存目錄留唯一一份錄音。

```bash
%%bash
set -e
cd /content/SingingVocoders
rsync -a --delete /content/drive/MyDrive/vocoder-ft/dry/ /content/dry/
python process.py --config configs/local_ft.yaml --num_cpu 2 --strx 1
python - <<'PY'
from pathlib import Path
from utils.config_utils import read_full_config

d = Path("/content/data-index")
rows = (d / "train").read_text().splitlines()  # val_num=0: all successful files
split = {k: [p for p in rows if Path(p).is_relative_to(f"/content/prepared/{k}")]
         for k in ("train", "valid")}
assert all(split.values()) and sum(map(len, split.values())) == len(rows), "Check preprocessing errors and input folders"
for k, paths in split.items():
    (d / k).write_text("\n".join(paths) + "\n")
    print(k, len(paths))
batch_size = read_full_config(Path("configs/local_ft.yaml"))["batch_size"]
batches_per_epoch = (len(split["train"]) + batch_size - 1) // batch_size
print("Production val_check_interval:", batches_per_epoch)
print("Production max_updates for 1, 2, 4 epochs:", [2 * batches_per_epoch * n for n in (1, 2, 4)])
PY
```

**Cell 4 — Train、續跑和估時。** 先將以下設定另存為 `configs/smoke.yaml`，用 `EXP=smoke` 測 preprocess → training → validation → checkpoint；不要續跑 smoke。

```yaml
base_config: configs/local_ft.yaml
max_updates: 20
val_check_interval: 5
```

正式跑用 `EXP=multisinger-v1`。另存 `configs/multisinger-v1.yaml`，以 `base_config: configs/local_ft.yaml` 為第一行，再用 Cell 3 印出的數字填入 `val_check_interval`（每個 epoch 的 batch 數）和 `max_updates`。先填 1 個 epoch 的 `max_updates`，確認備份後才提高到 2、4 個 epochs，之後依 held-out 結果決定是否繼續。這是從 run 開始累計的 optimizer step 數，不是額外步數：每個 batch 各做一次 G/D 更新，所以 `max_updates = 2 × batches_per_epoch × epochs`。

正式分段只在完整 epoch 結束時停下：Lightning 2.5.0 能還原 batch 計數，但這個單 GPU recipe 的 DataLoader 不會還原讀取位置。用中途 checkpoint 續跑，會重讀 epoch 開頭而可能跳過尾段。沿用同一個 `EXP` 時保持資料 split 和 `batch_size` 不變；若有改動，重跑 Cell 3 算新值並用新的 `EXP`。

**未實測時間**：用 100 個 batch 的 `s/it`（若顯示 `it/s` 則取倒數）外推；例如實測 0.5–2 s/batch 的話，2000 batch 約 17–67 分鐘，另加 preprocess、validation、Drive I/O，並非 T4 預測。

將 `--work_dir` 放在 SingingVocoders repo 內，不要指向 Drive 或連到 Drive 的 symlink。上游 checkpoint callback 會解開 symlink，並要求 checkpoint 路徑在目前工作目錄下，否則會在儲存時報 `ValueError`。Checkpoint 在 validation 後才儲存：這個 recipe 的段末 `max_updates` 必須是 `2 × val_check_interval` 的倍數。以下會核對最新 checkpoint 的 step 確實等於該段目標，才複製到 Drive；只有較早的 checkpoint 不算成功。

```bash
%%bash
set -e
cd /content/SingingVocoders
EXP=multisinger-v1  # use smoke for the 20-step trial
CONFIG="configs/$EXP.yaml"
RUN="experiments/$EXP"
BACKUP="/content/drive/MyDrive/vocoder-ft/runs/$EXP"
if [ ! -d "$RUN" ] && [ -d "$BACKUP" ]; then
  mkdir -p "$RUN"
  rsync -a "$BACKUP/" "$RUN/"
fi
TARGET=$(python - "$CONFIG" <<'PY'
import sys
from pathlib import Path
from utils.config_utils import read_full_config

config = read_full_config(Path(sys.argv[1]))
steps = config["max_updates"]
if steps <= 0 or steps % (2 * config["val_check_interval"]):
    raise SystemExit("max_updates must be a positive multiple of 2 × val_check_interval")
print(steps)
PY
)
# Only for the verified OpenVPI checkpoint and your own checkpoints.
TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD=1 python train.py \
  --config "$CONFIG" --exp_name "$EXP" --work_dir "$PWD/experiments"
python - "$RUN" "$TARGET" <<'PY'
import re
import sys
from pathlib import Path
from utils.training_utils import get_latest_checkpoint_path

latest = get_latest_checkpoint_path(sys.argv[1])
target = int(sys.argv[2])
match = re.search(r"steps_(\d+)", Path(latest).name) if latest else None
if not match or int(match[1]) != target:
    raise SystemExit(f"Expected checkpoint at step {target}; found {latest}. Drive backup skipped.")
PY
mkdir -p "$BACKUP"
rsync -a "$RUN/" "$BACKUP/"
```

重連後重做 Cell 2–3（或從 Drive 還原 `prepared/` 和 `data-index/` 到**相同絕對路徑**）。在 SingingVocoders repo root 執行 `cp /content/drive/MyDrive/vocoder-ft/runs/multisinger-v1/config.yaml configs/multisinger-v1.yaml`，取回正式 run 的設定。接著將該檔的 `max_updates` 改為下一段的累計目標（必須大於最後一次備份的 step），不要改 `val_check_interval`。重跑 Cell 4 時，同一 `EXP` 會還原已備份的 run，並由上游自動載入最新 checkpoint；新的 `EXP` 才會從官方 checkpoint 起步（設定檔也用同名）。Drive 備份包括 `config.yaml`、checkpoints 和 TensorBoard logs，不刪較舊的備份；需要時手動清理。若 Colab 在一段中途斷線，只能從最後一次成功備份續跑。

## 4. M4 Mac mini：建議用 CPU preprocess / export

`process.py` 用 CPU tensors，沒有必要開 MPS；在 Mac 可用同樣流程，將 `/content/...` 改成本機路徑。Export/ORT CPU parity 亦不需 NVIDIA。建議用 arm64 Python、版本匹配的 `torch/torchaudio`；依賴（尤其 `pyworld`）的 wheel／編譯未在本機 Mac 驗證。

訓練不是「程式寫死 CUDA」：單裝置 strategy 有 MPS 分支，且此 recipe 的 MiniNSF 累積相位用 float32。然而 `pc_aug` 和 mel loss **即使 `use_stftloss: false`** 仍會跑需反向傳播的 complex `torch.stft`；MPS 的 FFT／complex backward、padding 或 convolution operator 是否支援取決於 PyTorch/macOS，沒有在 M4 跑過，**不能斷言必定成功或哪個 op 必定壞**。若想驗證，設 `pl_trainer_accelerator: mps`、devices 1、FP32、batch 2，跑 20 logged steps，確實看到 G/D 更新及 validation/checkpoint。遇到不支援的 op 可試 `PYTORCH_ENABLE_MPS_FALLBACK=1`（不是所有 op 都能 fallback）；若錯誤、NaN、記憶體壓力或 CPU fallback 太慢，就用 Colab，別為遷就 MPS 關掉 pitch-control augmentation。M4 未做訓練 benchmark，速度不能承諾。

## 5. Export + parity

先在 SingingVocoders root，把指定 checkpoint 匯出為 DiffSinger 格式（它要讀 checkpoint 同層的 `config.yaml`）。在只有 CPU 的機器，如果來源 checkpoint 記錄 CUDA storage，先用 `torch.load(..., map_location="cpu", weights_only=False)` 讀取可信 checkpoint 再 `torch.save` 到另一處，保留同層 `config.yaml`；上游 `export_ckpt.py` 本身未指定 `map_location`。

```bash
CKPT=/path/to/runs/multisinger-v1/model_ckpt_steps_1000.ckpt  # choose an existing file
TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD=1 python export_ckpt.py \
  --ckpt_path "$CKPT" --save_path /path/to/candidate/model.ckpt
```

它只產生 `model.ckpt` 和 `config.json`。以下 script 保存為 `export_opentune.py`（Colab 可用 `%%writefile /content/SingingVocoders/export_opentune.py`），從 SingingVocoders root 跑 `python export_opentune.py /path/to/candidate`。這個 wrapper 的 transpose、squeeze、dynamic axes 和 opset 17 與 [DiffSinger exporter](https://github.com/openvpi/DiffSinger/blob/17d8140b04baf8ad0cff8338bb59d3c6325e3ead/deployment/exporters/nsf_hifigan_exporter.py) 相同。先保留 FP32，不做量化；`onnx.checker` 也可用 `python -c 'import onnx; onnx.checker.check_model("/path/to/candidate/hifigan.onnx")'` 另查。

```python
import json
import sys
from pathlib import Path

import numpy as np
import onnxruntime as ort
import torch

from models.nsf_HiFigan.models import AttrDict, Generator

root = Path(sys.argv[1])
cfg = json.loads((root / "config.json").read_text())
cfg.setdefault("noise_sigma", 0.0)
assert cfg["mini_nsf"] and cfg["pc_aug"] and cfg["noise_sigma"] == 0
assert tuple(cfg[k] for k in ("sampling_rate", "num_mels", "hop_size",
                              "n_fft", "win_size", "fmin", "fmax")) == (44100, 128, 512, 2048, 2048, 40, 16000)

class Vocoder(torch.nn.Module):
    def __init__(self):
        super().__init__()
        self.generator = Generator(AttrDict(cfg))
        self.generator.load_state_dict(
            torch.load(root / "model.ckpt", map_location="cpu", weights_only=True)["generator"],
            strict=True,
        )
        self.generator.remove_weight_norm()

    def forward(self, mel, f0):
        return self.generator(mel.transpose(1, 2), f0).squeeze(1)

torch.set_num_threads(2)
model = Vocoder().eval()
rng = np.random.default_rng(0)

def inputs(t):
    mel = rng.uniform(-9, -2, (1, t, 128)).astype(np.float32)
    f0 = rng.uniform(120, 360, (1, t)).astype(np.float32)
    f0[:, 7:11] = 0
    return torch.from_numpy(mel), torch.from_numpy(f0)

with torch.no_grad():
    if len(sys.argv) > 2:  # optional: compare starting PyTorch weights to stock ONNX
        dest = Path(sys.argv[2])
    else:
        dest = root / "hifigan.onnx"
        torch.onnx.export(
            model, inputs(10), str(dest), dynamo=False, opset_version=17,
            input_names=["mel", "f0"], output_names=["waveform"],
            dynamic_axes={"mel": {1: "n_frames"}, "f0": {1: "n_frames"},
                          "waveform": {1: "n_samples"}},
        )
    opts = ort.SessionOptions()
    opts.intra_op_num_threads = 2
    session = ort.InferenceSession(str(dest), opts, providers=["CPUExecutionProvider"])
    assert [(i.name, i.type) for i in session.get_inputs() + session.get_outputs()] == [
        ("mel", "tensor(float)"), ("f0", "tensor(float)"), ("waveform", "tensor(float)")]
    for t in (32, 123):
        mel, f0 = inputs(t)
        want = model(mel, f0).numpy()
        got, = session.run(["waveform"], {"mel": mel.numpy(), "f0": f0.numpy()})
        assert got.shape == want.shape == (1, 512 * t)
        assert np.isfinite(got).all()
        error = got - want
        peak, rms = abs(error).max(), np.sqrt(np.mean(error**2))
        print(t, got.shape, f"max={peak:.3g} rms={rms:.3g}")
        assert peak < 1e-3 and rms < 1e-4, "Inspect export/runtime differences before app test"
```

這兩個 tolerance 是 CPU smoke check 建議值，不是音質門檻。用 32／123 frames 和混合 positive／zero F0，已驗證**原版** PyTorch → 原版 ONNX 在 Linux CPU 的 max error 分別約 `2.43e-7`／`5.02e-6`。完成新 export 後亦用真實演唱片段再比一次；沒有用新訓練權重跑過 export 或平台加速。

## 6. 放進 OpenTune，本機判定是否值得換

1. **安全交換：**複製現用的 models folder 到新資料夾，保留 `fcpe.onnx` 和其他模型，只把該份 `hifigan.onnx` 換成 candidate。到 **Preferences → Audio → Choose Models Folder** 選新資料夾，再重開 OpenTune／DAW。在 log 搜 `VocoderDomain: loading modelPath=` 確認路徑；反向比較時改回原 folder 並重開。不要覆蓋 installer 或已簽名 app bundle 內的原模型。
2. **三 backend smoke：**先在 CPU render 同一乾聲，再在 Mac 試 CoreML、Windows 試 DirectML；log 的 `VocoderFactory` 會報 backend 或 fallback。不能把靜默 fallback 當加速通過。確認模型成功開啟、輸出長度正常、無 NaN/爆音，聽接縫並比 pitch；不要要求不同 provider 的 samples 完全相同。Linux 只查過 CPU，CoreML/DirectML 未實機驗新模型。
3. **公開素材比較：**先依 [RealVocalRegression README](../Tests/RealVocalRegression/README.md) build Linux `vocal_probe` 和下載原版 pinned models。公開 smoke CTest 不代表新模型音色通過；用**有權使用、未訓練過**的公開乾聲（例如 held-out VocalSet）直接呼叫 probe，兩次用同一 FCPE 和輸入，抽取 `original.f32` 和 `tuned.f32` 去聽或比較。原版和 candidate 都先關 timbre post-process 做純 vocoder 比對，再可兩邊一同加 `OPENTUNE_REGRESSION_VOCODER_TIMBRE=1` 做第二組。`scoring.py` **即使 `--measure-only`** 仍驗 stock model SHA；不要改寫 pinned model 或重錄 baseline 來過關。

   ```bash
   ffmpeg -i held-out.wav -ac 1 -ar 48000 -f f32le held-out.f32
   PROBE="$HOME/.cache/opentune-vocal-build/vocal_probe"
   STOCK="$HOME/.cache/opentune-regression/models"
   "$PROBE" "$STOCK/fcpe.onnx" "$STOCK/hifigan.onnx" held-out.f32 stock
   "$PROBE" "$STOCK/fcpe.onnx" /path/to/candidate/hifigan.onnx held-out.f32 candidate
   ffplay -f f32le -ar 44100 -ac 1 candidate/original.f32
   ```

   如要數字，比照 `scoring.py`：`to_metric_rate` 將 dry (48 kHz) 和兩版 render (44.1 kHz) 轉 24 kHz，切齊同一段，`estimate_f0` 取 dry voiced mask，以 `cepstrum` / `distance` 比 dry 的 12 維非 DC log-mel cepstral distance（越低越接近，仍需聽）。AUTO 的距離會受 pitch 改變影響，不要只挑最好聽的一句。
4. **一定要試 +400¢。** 在 app 對 held-out 乾聲中穩定且不超出 pitch estimator 範圍的音符移高 4 semitones，確認走 vocoder，比較 stock/candidate。若拿得到同一段的 mel 和 `f0` tensor，可固定 mel 並把正值 `f0` 乘 `2**(4/12)`（0 保持 0）做 CPU 測試。用獨立 pYIN 比 `dryF0 * 2**(4/12)`，記錄共同 voiced frames 的 median / p95 cents error 和 voiced coverage。不能只看 UI 已移高；若偏向原音、出現 octave jump／voicing 下降，或顯著比 stock 差，就不換。
5. **提交給維護者：**在授權容許且同意的共享位置提供 candidate ONNX、SHA-256、母 checkpoint 與 repo revision、實際 config／step、資料來源／授權摘要（不用原錄音）、PyTorch parity、公開 A/B 與 +400¢ 數字、已測 backend。由維護者以原版和 candidate 跑同一私有 regression gate，保留模型指紋差異；不要提交 regression 音檔或改寫 baseline。

**出門前：** ☐ 多歌手＋未見歌手 holdout　☐ 權重／錄音權利可用　☐ 兩種長度 CPU parity　☐ +400¢ 仍準、無 pitch drift　☐ A/B 聽過擦音／breath／seam　☐ 私有 gate 通過才考慮換預設。

已核對來源：OpenTune `09ffe8c0`、[SingingVocoders `5a0f0d9`](https://github.com/openvpi/SingingVocoders/tree/5a0f0d9233adc66124dad7419fed03f3fb027d73) 的 recipe／train／preprocess／export 及官方兩份 checkpoint。**未執行新訓練**；Colab runtime / VRAM / 訓練時間、M4 MPS 訓練和新權重的加速相容性實測仍待做。
