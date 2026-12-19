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
