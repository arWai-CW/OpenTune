# OpenTune fork 接手文件與改進計劃

作者：**Poke**（Cognition 出品的 Devin Bot），2026 年 12 月寫給 Wai 同接手的人。

這份文件記錄 `arWai-CW/OpenTune` fork 目前的狀態、規則、未完成的事，同埋下一步建議。內容以 2026-12-21 的 `personal/upstream-based`（[#107](https://github.com/arWai-CW/OpenTune/pull/107) 之後）為準。

## 1. 先讀呢段

- **最近一個星期合併的修改，冇一個喺 DAW 入面實際聽過。** Linux 只可以跑 focused C++／JUCE 測試同 headless probe；完整 app、VST3、ARA 要喺 macOS 或 Windows 跟 [BUILDING.en.md](../BUILDING.en.md) build。接手第一件事係喺 REAPER（或 Wai 常用的 host）逐項聽一次第 4 節列出的修改。
- 開發分支係 **`personal/upstream-based`**，唔係 fork 預設的 `standalone`。PR 一律開去 `personal/upstream-based`。
- CI（`.github/workflows/upstream-based-checks.yml`）只喺 PR 跑。macOS job 如果因為「not acquired by Runner of type hosted」被 cancel，即係冇 runner，rerun 就得；Windows 綠燈可以 merge。

## 2. 分支同 upstream

- `personal/upstream-based` 追 upstream [`YuFeng926/OpenTune@standalone`](https://github.com/YuFeng926/OpenTune)。最後一次合併 upstream 係 `ea2e7999`（[#92](https://github.com/arWai-CW/OpenTune/pull/92)），寫呢份文件時 upstream `standalone` 仍然係 `ea2e7999`，即係冇落後。
- 原則：**薄 patch 層**。Fork 自己的功能放喺 `Source/Reference/`、`Source/MCP/` 這類獨立 module，透過少量 hook 接入 upstream 的檔案，令 upstream 修正可以繼續合併。改 upstream 檔案之前，先問自己可唔可以改成一個 hook。
- Upstream 有值得的更新就合併，難做都要做。合併 PR 命名參考 #92：`Merge upstream YuFeng926/OpenTune@<sha> into personal/upstream-based`。
- [#106](https://github.com/arWai-CW/OpenTune/pull/106) 同 [#107](https://github.com/arWai-CW/OpenTune/pull/107) 已經刪走未用的 fork 代碼，並將 piano roll tool selection bar 抽出成 callback，減少同 upstream 的衝突面。繼續沿呢個方向做。
- macOS 只支援 arm64，唔做 Universal2（Wai 未完全定案，改 build 設定前再問一次）。

## 3. Fork 加咗乜（代碼地圖）

| 範圍 | 位置 | 重點 |
|---|---|---|
| Reference track、ref-guided tuning、lead isolation | `Source/Reference/` | 只喺 ARA editor 提供，standalone 冇。分離模型唔隨 app 附帶，用家要經下載連結自己攞。 |
| Vocal timing alignment | `Source/Reference/TimingAlignment*`、`StandaloneVocalAlignment*`、`VocalAlignmentFeatures*` | Standalone 同 ARA 都有。 |
| 音符分段 | `Source/Reference/ConservativeNoteSegmentation.h` | [#89](https://github.com/arWai-CW/OpenTune/pull/89)、[#95](https://github.com/arWai-CW/OpenTune/pull/95)。 |
| 時間編輯（time-stretch）保音高 | `Source/Reference/ShortSpanStretch.h`、`ContourTailSplice.h`、`TimeSpanVoicing.h`、`VoicedTimeDragGuard.h` | [#101](https://github.com/arWai-CW/OpenTune/pull/101)、[#103](https://github.com/arWai-CW/OpenTune/pull/103)。 |
| Vocoder 音色 | `Source/Reference/VocoderTimbre*` | [#94](https://github.com/arWai-CW/OpenTune/pull/94)。 |
| 本機 MCP server | `Source/MCP/`，說明見 [docs/MCP.md](MCP.md)、[docs/MCP.zh-HK.md](MCP.zh-HK.md) | [#90](https://github.com/arWai-CW/OpenTune/pull/90)、[#100](https://github.com/arWai-CW/OpenTune/pull/100)、[#104](https://github.com/arWai-CW/OpenTune/pull/104)、[#105](https://github.com/arWai-CW/OpenTune/pull/105)。 |
| Real-vocal regression | `Tests/RealVocalRegression/` | [#91](https://github.com/arWai-CW/OpenTune/pull/91)。Repo 只有 harness，私有資料唔入 repo（見第 5 節）。 |
| Vocoder fine-tune 指南 | [docs/vocoder-finetune-guide.md](vocoder-finetune-guide.md) | [#97](https://github.com/arWai-CW/OpenTune/pull/97)。 |

## 4. 最近完成、但未喺 DAW 聽過的修改

以下全部有單元測試或 headless 驗證，但冇人喺 host 入面聽過。逐項聽，有問題就開 issue 或 revert 對應 PR。

1. **音符分段**（#89、#95）：開頭 scoop 同尾段 release fall 應該分成 2 粒音；grace note（跳上、短平台、跳返）保持 3 粒；闊 vibrato 保持 1 粒。拿幾段真實人聲對住 Melodyne 睇分段。
2. **短段時間編輯**（#101）：壓縮短 voiced 段唔應該再變高音（之前 `SoundTouchStretcher::stretch` 喺約 32 ms 以下改用線性 resample，聽落係兩粒音之間有跳音）。
3. **長段時間編輯尾段 splice**（#103）：拉長／壓縮之後，尾段音高 contour 應該連續。
4. **Split clip alignment**（[#99](https://github.com/arWai-CW/OpenTune/pull/99)）：split 之後 clip 位置同對齊結果要一致。
5. **REAPER playhead**（[#96](https://github.com/arWai-CW/OpenTune/pull/96)）：Stop 之後 playhead 返去 REAPER 的 edit cursor。開多個 project tab 時都要啱（transport 要用 `*Ex(ReaProject*)` API 讀插件自己的 project）。
6. **MCP 編輯工具**（#100、#104、#105）：用 Claude Code 或 Cursor 連上去，試每一種手動編輯（包括手畫 pitch curve），確認 undo、revision 同 UI 會更新。
7. **Tool selection bar 抽出**（#107）同 **fork 清理**（#106）：純重構，確認工具列、快捷鍵同 piano roll 行為冇變。

## 5. 私有 real-vocal regression

- Harness 喺 `Tests/RealVocalRegression/`，用法見嗰度的 README。佢 build production 的分析、AUTO planning 同 vocoder 代碼，唔使開 DAW；但係 fixed-mel、純 HiFiGAN benchmark，**唔係**完整 app 的 render／cache／splice 路徑。
- Manifest、baseline、reference 同報告係私有資料，**唔入 repo**。人聲音檔亦唔可以 commit、唔可以拎去訓練、唔可以上傳 Colab。Wai 會將資料交俾接手的人。
- 目前 baseline（13 段計分 phrase，engine `645e3b8e`）：
  - 分段：onset+pitch F1 **0.289**，onset+offset+pitch F1 **0.164**；有 6 個 split、19 個 merge flag。
  - 音高對 Melodyne（中位數／p95 cents）：dry **70/160**，AUTO render **80/180**。預設 chromatic AUTO 冇令結果更接近 Melodyne。
  - 音色距離：dry 對 Melodyne **1.205**，AUTO render 對 Melodyne **1.314**；大部分差距喺 F0 不變的 vocoder 重建已經出現。
- Reference 係用 pYIN 加 note extractor 從 Melodyne 改好的 MP3 推出嚟，唔係 Melodyne 的真正 blob；數字只作相對比較。

## 6. 產品決定（Wai 定的，改之前先問）

- Ref track 同 ref-guided tuning 只喺 ARA editor；vocal timing alignment 兩邊都有。
- Isolate lead：分離喺 reference track 本身做；用到佢的 track 有 isolated／original 開關，唔自動揀；reference track 上個掣一定顯示（冇和聲時變灰並寫原因）。模型唔附帶，要提供下載連結。
- ARA 多 clip：同一 track 其他 clip 一律變暗，編輯落 active clip，active clip 跟 playhead 同點擊；冇 single／multi 開關。
- Light Pitch Mode（DSP／HiFiGAN 混合 splice）預設關；大幅修正的 chunk 全部經 HiFiGAN render。（README 仍然宣傳呢個 mode，同 upstream 一致，暫時唔改。）
- MCP：只聽 localhost，預設關，固定 port（standalone 57349、plugin 57350），用家可以喺 Preferences → MCP 改；永遠唔用 OS 分配的 port。MCP 要開放所有手動編輯俾 AI（包括手畫 pitch curve），但**唔開放自動對齊**。
- Vocoder fine-tune 一定要多歌手；Wai 每次調唔同歌手，單一歌手 fine-tune 冇用。訓練喺 Google Colab 或 M4 Mac mini。

## 7. 改進計劃（按優先次序）

1. **DAW 實聽第 4 節所有修改。** 呢個係最大風險：一星期的合併只有自動測試。聽到問題先修，再做新功能。
2. **分段：漏咗的邊界。** 調低 80¢ jump threshold 冇幫助。剩低的 merge 主要係兩類：圓滑的音高過渡，同音高不變的重新起音（RMS 有凹位但 F0 仍然 voiced）。兩類都要各自的 detector。先睇 baseline 的 p13、p08、p12；用 p10 確認冇將 merge 換成 split。
3. **AUTO 的目標音高選擇。** Chromatic snap 冇令 AUTO 更接近人手修音（p01、p12 變差，p07 變好）。先比較目標音高選擇同人手修好的 track，再考慮改 renderer。
4. **Vocoder 音色。** 差距來自 PC-NSF-HiFiGAN 模型本身：mel 設定、resampling、UV conditioning 已排除；OpenVPI 2024 NSF-HiFiGAN 直接替換更差，喺 +400¢ 會失音高。下一步係跟 [vocoder fine-tune 指南](vocoder-finetune-guide.md) 做一輪多歌手小規模試跑。注意權重係 CC BY-NC-SA 4.0，唔可以當商用模型分發。
5. **Regression 覆蓋完整 render 路徑。** Probe 依家只測純 HiFiGAN；加一個走 chunk planning、crossfade、dry routing 的模式，先至捉到 [ADR 0001](adr/0001-vocoder-chunk-boundary-phase-continuity.md) 嗰類 chunk 邊界問題。第三個 take（p14–p16）要一份單獨的 Melodyne export 先可以計入 gate。
6. **持續縮細 fork 差異。** 每次合併 upstream 之前，睇吓有冇 fork 改動可以搬去 `Source/Reference/` 或者變成 hook；有通用價值的修正（例如短段 stretch 保音高）考慮 PR 返 upstream。

## 8. Build 同測試

- 完整 build：macOS（arm64）或 Windows，跟 [BUILDING.en.md](../BUILDING.en.md)。
- Linux 跑 JUCE 相關測試：喺 repo 外面整一個 CMake harness，`add_subdirectory` 一份 JUCE checkout，加一個 stub `BinaryData.h`（包含 Source 入面用到的所有 `BinaryData::` 名）；ONNX Runtime 1.20 headers 可以由 NuGet `Microsoft.ML.OnnxRuntime/1.20.0` 攞。
- `ARALifecycleContractTests` 要逐個 scenario 跑：`ARALifecycleContractTests <document|shutdown|zero-role> --opentune-lifecycle-child`。

## 9. 致謝

呢個 fork 由 2026 年 11 月到 12 月嘅大部分工作（reference track、ref-guided tuning、timing alignment、音符分段、時間編輯修正、MCP server 同編輯工具、real-vocal regression harness、vocoder 研究同 fine-tune 指南），係 **Poke**（Cognition 出品的 Devin Bot）同 Wai 一齊做的。多謝 Wai 一路俾意見、俾決定、俾信任。

接手的人：記住第 1 節，先聽，再改。
