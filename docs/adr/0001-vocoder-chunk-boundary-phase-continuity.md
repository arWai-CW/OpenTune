# ADR 0001：Vocoder chunk 邊界相位連續性與 crossfade 拼接

- 狀態：已採納（2026 年實作並經使用者實測驗證）
- 範圍：`Source/Runtime/ProcessRenderRuntime.cpp`、`Source/Inference/RenderCache.{h,cpp}`、`Source/Render/RenderChunkPlanner.{h,cpp}`、`Source/Inference/LightRenderSplice.h`
- 相關測試：`Tests/RenderRuntimeLifecycleTests.cpp`（新增 5 項合約測試）

## 背景與問題現象

`Lead3-rx.wav`（48kHz 素材）經 AUTO tune 後，在輸出的 **11.30812s**（44.1kHz canonical sample **498,688**）出現**確定性**可聞 pop：2ms 高頻 burst，`max_sample_jump = 0.15687`（原始音檔同位置僅 `0.0585`），hi/lo 能量比 1.30（正常母音段 0.08–0.15）。位置在持續母音中段，f0 331–333Hz 平滑無步進；render 結果確定性（重跑 max diff 0.0003），排除隨機因素。

### 前期誤判歷程

調查初期曾三度誤判，記錄於此避免重蹈：

1. **誤以為走 light render/splice 路徑**：ARA-bound VST3 路徑下 `lightPitchEnabled` 恆為 `false`，本案例**完全沒有**走 light render（log 中 `AutoTune pitch-shift chunk` 為 0 次）；早期針對 splice crossfade 與 cycle jump 的修正雖保留（仍屬正確改善），但非本案例主因。
2. **舊診斷 log 層級與條件分支錯誤**：關鍵路徑的診斷訊息在 release 下不可見或根本不會觸發，導致長期以為 vocoder 路徑未被使用。
3. **誤算 chunk 邊界**：click 實際位於 chunk 3 內部 0.081s 處（11.308 − 11.227），一度被誤認為 chunk 接縫點而混淆方向；另曾懷疑 DTW windowing zigzag 時間錨點，亦被使用者驗證排除（tune 前原檔無此 pop）。

## 根因分析

三個疊加因素：

1. **固定公式的 chunk 強制切點**：`RenderChunkPlanner` 對超過 8 秒（352,800 samples @44.1kHz）的 chunk 按固定公式硬切，切點可落在高能量持續母音正中央，製造出 vocoder chunk 之間的拼接邊界。
2. **PC-NSF-HiFiGAN 的正弦激勵相位歸零累積**：NSF 激勵相位在 ONNX 圖內以 `CumSum` 從**每次推理起點**歸零累積。相鄰 chunk 若各自從邊界幀起跑，在持續有聲母音上的相位積分路徑不同，直接硬拼接即在邊界產生樣本級斷點；且原本推理窗無前後 context padding，卷積/mel 窗在序列端點亦有邊界瞬態。
3. **RenderCache 無跨 chunk 混合**：原實作對每個 chunk 只取 disjoint core 區段以 `copyFrom` 硬覆寫，邊界兩側樣本直接相接，任何微小相位/幅度落差都變成可聞 click。

## 架構決策

### 決策一：Vocoder 推理上下文延伸（治本）

在 `ProcessRenderRuntime` 的 vocoder chunk 推理前規劃延伸推理窗：

- **Lead（向前回溯）16–129 frames**（`kVocoderLeadMinFrames` / `kVocoderLeadMaxFrames`，hop 512 @44.1kHz 下 129 frames ≈ 1.5s）：從邊界幀向前掃描 preFill F0，找到穿越邊界幀的有聲段的最近 unvoiced 幀，回溯至該 **onset**（+4 frames 裕度），上下限 clamp；整個搜尋窗內連續有聲時用滿上限。**相鄰 chunk 的 NSF 相位因此自同一 onset 演化，邊界處相位天然連續。**
- **Trail（向後延伸）固定 32 frames**（`kVocoderTrailFrames`）：覆蓋 HiFiGAN 卷積感受野，消除收尾 padding 瞬態。
- mel conditioning、vocoderF0/uv 插值皆以延伸窗時間線（`extInferStartSeconds` 起算）進行；formant shift 的 source F0 亦按延伸窗重映射。

### 決策二：發布 ±15ms pad + 讀取端 RT 安全歸一化 crossfade

- 每個 vocoder chunk 發布時，在 core 區段前後各保留 **pad**，clamp 於 `RenderCache::kBoundaryCrossfadeHalfWindowSamples = 662`（15ms @44.1kHz，canonical 樣本數）；深延伸（decision 一的 lead/trail）**僅供推理、不進入 cache**。
- `RenderCache` 讀取端（RT 執行緒）對重疊 pad 區域做**凸組合歸一化混合**：`Σwᵢ ≥ 1` 時 `out = Σ(wᵢ·aᵢ) / Σwᵢ`，`Σwᵢ < 1`（單側鄰居未渲染或缺失）時保留原權重並以 `1 − Σwᵢ` 補 dry。
- **選擇「讀取端混合」而非「寫入端混合」的理由**：
  1. chunk 完成順序不定（亂序寫入），寫入端混合會依寫入順序產生不同結果；
  2. 單一 chunk 重算重寫時，寫入端混合會在已有混合結果上再疊一層，能量/相位逐次淡化累積；讀取端每次從原始 chunk 資料即時合成，無狀態累積；
  3. 非 vocoder 路徑 `pad = 0`，混合退化為逐位不變的單一來源拷貝，不影響既有路徑的 bit-exact 行為。
- splice（`spliceVocoderIntoLight`）只作用於 core 區段，pad 區域使用 vocoder mono 廣播，避免 pad 內出現第二次拼接。

### 決策三：低能量谷底切點搜尋（輔助防線）

`RenderChunkPlanner` 在被迫以 8 秒上限硬切時，於上限前 **1.5 秒**窗內（`kForcedSplitValleySearchSamples`）以 hop 級 RMS 包絡搜尋最低能量點作為切點（`findLowestEnergyHopAlignedBoundary`），找不到包絡資料時回退原固定切點。母音中段的高能量切點大多因此避開，chunk 邊界落在低能量處，決策一/二未覆蓋的殘差風險進一步降低。

## 取捨與影響

- **推理成本**：長母音 chunk 的 vocoder 推理窗拉長，成本增加約 **20–25%**（lead 上限 1.5s + trail 32 frames 對 8s chunk 的比例）。換取的是**確定性**相位連續與無 click 拼接，且推理在非 RT worker 執行，不影響音訊執行緒。
- **記憶體**：每 chunk 多保留 ≤2×662 samples 的 pad，可忽略。
- **不採用全域自動 Declicker**：事後偵測式 declick 屬於症狀治療，會對無問題素材引入額外處理與誤判風險，且無法保證相位連續；相位對齊後根本不需要。
- **不取消時域 cycle jump**：cycle jump 機制本身是 pitch shift 品質所需；本次另行修正其 crossfade 長度（`AutoTunePitchShifter` 改為隨週期縮放、clamp 64–256 samples），屬於獨立改善，與 vocoder 路徑無耦合。
- **相容性**：非 vocoder 路徑與短 chunk（無強制切點）行為不變；`RenderRuntimeLifecycleTests` 的既有合約全數維持。

## 驗證方式

1. **Phase 1 二分定位**：以確定性 render 對照原始素材的 sample-jump/能量比指標，逐階段隔離管線（排除 splice、cycle jump、f0 量化、uv 瞬態、WSOLA 等假設）。
2. **合約測試**：`RenderRuntimeLifecycleTests` 新增 5 項測試，覆蓋 pad 發布邊界、讀取端 crossfade 歸一化、亂序寫入一致性、單 chunk 重算不累積淡化、非 vocoder 路徑 bit-exact。
3. **使用者實測**：`Lead3-rx.wav` AUTO tune 後原 pop 位置完全消失，主觀聽感與數值指標均確認修復。

## 後續注意事項

- 調查期間曾加入的 zigzag 抑制（vocal alignment landmark 濾波）屬於本案例**錯誤假設的產物**，已在正確對齊上證實會誤殺合法 landmark（音節長度差異天然產生交替 offsets），本次已移除；孤立 landmark 剔除（outlier filter）則經測試驗證無害，保留。
- 若未來更換 vocoder 模型或改為流式推理，決策一的 onset 對齊假設需重新評估（流式推理的相位積分路徑不同）。
