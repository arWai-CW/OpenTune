# OpenTune MCP 點樣加

[English guide](MCP.md)

## 1. 喺 OpenTune 開
1. 開 OpenTune（standalone 或者 DAW 入面個 plugin editor）
2. **Preferences → MCP** → 剔 **Enable local MCP server**
3. 抄低顯示嗰條 URL：
   - Standalone：`http://127.0.0.1:57349/mcp`
   - DAW plugin：`http://127.0.0.1:57350/mcp`
4. 要改 port：輸入 1024–65535 → **Apply port**。被佔用會出錯，唔會自己轉 port

editor 要開住 server 先會行。唔用嗰陣記得熄。

## 2. 加落 AI client

**Claude Code**
```
claude mcp add --transport http opentune http://127.0.0.1:57349/mcp
```
（plugin 就用 57350）

**Cursor**（`~/.cursor/mcp.json`）/ 其他收 JSON 嘅 client：
```json
{
  "mcpServers": {
    "opentune": { "type": "http", "url": "http://127.0.0.1:57349/mcp" }
  }
}
```

**Claude Desktop**（喺本機 config `claude_desktop_config.json` 用 mcp-remote 接駁，需要 Node）：
```json
{
  "mcpServers": {
    "opentune": {
      "command": "npx",
      "args": ["-y", "mcp-remote", "http://127.0.0.1:57349/mcp"]
    }
  }
}
```
改完重開 client。

## 3. 比 AI 參考
- **Inst**：standalone 將 backing mix import 落自己一條 track（同 Harmony 揀 backing 一樣）；DAW 就放喺 ARA 睇到嘅 track。AI 用 `get_inst` 讀，得 clip 名同位置，冇聲音同 chord
- **Ref vocal**：只係 ARA editor，用 **Pitch Reference Track** 揀；用 isolated lead 要等分析完先

## 4. 叫 AI 做嘢
- 先叫佢 `list_tracks`
- 再叫佢 `check`：OpenTune 自己計每粒 note 嘅 cent / ms 偏差，會 flag 走音、修過頭（vibrato 被壓平）、怪 onset/tail、同 ref 唔夾
- 例：「用 opentune check 第一條 vocal track，列出 flag 咗嘅 note 同點解」
- Threshold 可以調，例如 `offPitchCents`（預設 25）、`referenceMs`（預設 45）

而家淨係讀同分析，AI 唔可以改 note（phase 2 先加，會行 undo）。Flag 只係提你去聽，故意嘅 scoop / vibrato 都可能被 flag。

## 5. 畀 AI 改音

上面係預設嘅唯讀用法。想畀 AI 改音，可以去 **Preferences → MCP** 另外剔 **Allow edits**。預設係關，OpenTune 會記住你嘅選擇。開咗之後，任何連到端點嘅本機 client 都可以改音，唔會逐次問你確認。熄返就會隱藏同禁用編輯工具，但照樣可以讀資料同分析。

先用 `get_notes` 拎 `editRevision` 同由 0 開始嘅 `noteIndex`。之後用 `edit_notes`，傳入 `clipId`、`editRevision` 同 1–32 個操作（每次只改一個 clip）：

- `set_target_pitch`：用 `targetMidi` 改目標音高（0–127，可以有小數）。
- `set_note_bounds`：用 `startSeconds` 同／或 `endSeconds` 改音符邊界。
- `split_note`：用 `splitSeconds` 拆音符；拆完每邊至少要有 20 ms（按原聲時間）。
- `merge_notes`：用 `nextNoteIndex` 合併右邊緊接嘅音符。
- `set_correction_strength`：用 `retuneSpeed` 調 0–1 修音力度，即介面嘅 **Retune Speed**。
- `set_note_parameters`：可以改 vibrato 深度／頻率、漂移、Flex Tune 同 Humanize。`set_pitch_transition` 改音符之間嘅滑音；`reset_drawn_pitch` 清除該音符入面嘅手畫修音。

時間用編輯器時間軸上嘅秒數。改咗編排或音符，就再用 `get_notes`；拆開或合併咗嘅音符唔可以喺同一次呼叫再用舊 index 改。

有任何一步唔合法就全部唔會改。有改動嘅呼叫只會新增一個 undo 步驟，叫 **AI (MCP): edit_notes**。回覆有改動前後嘅音符、新版 `editRevision` 同改完嘅 `check` 結果。

`edit_clip` 用同一套 `clipId` 同新版 `editRevision`，每次做一個手改操作。手畫曲線用 `draw_pitch`：畀 `startSeconds`、`endSeconds` 同按時間順序嘅 `points`（每點有 `timeSeconds` 同 `pitchHz`，頭尾要對應範圍）。仲可以畫音符、落線錨、擦除、刪除／還原音符、改音量、EQ、formant 同手動拉時間點。工具同欄位見[英文表格](MCP.md#let-a-local-client-edit-notes)。自動對齊冇開放。要 undo／redo，先用 `edit_history` 嘅 `list` 拎相應 ID，再用 `expectedId` 指定要還原邊一步。

可以叫 AI 先用 `get_inst` 睇伴奏嘅片段位置，再用 `get_reference` 讀你喺 ARA 揀好嘅參考人聲（有和聲可以先喺介面切到隔離主唱，等分析完成），跟住用 `check` 比較、改音，再用 `check` 複查。伴奏工具唔會聽音訊或者自動認和弦。
