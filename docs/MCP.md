# Local MCP tuning analysis

[廣東話設定指南](MCP.zh-HK.md)

Open **Preferences → MCP**, turn on **Enable local MCP server**, and copy the URL shown there. OpenTune remembers the opt-in, but the server runs only while the editor that owns it is open. Standalone defaults to **57349**, and the DAW plugin defaults to **57350**. OpenTune saves each port separately. A port saved by an earlier version that used one shared setting becomes the standalone port.

To change the port, enter a number from **1024 to 65535** and select **Apply port**. This restarts the listener if MCP is enabled. If the port is unavailable, OpenTune keeps your setting and shows an error instead of switching ports. If MCP is enabled in another OpenTune editor in the same app/plugin, turn it off there before enabling it here.

## Connect an AI client

This is a stateless Streamable HTTP endpoint on `127.0.0.1`, read-only by default. The examples use the standalone default. Use `http://127.0.0.1:57350/mcp` for the DAW plugin by default, or copy the URL in Preferences if you changed the port.

**Claude Code**

```sh
claude mcp add --transport http opentune http://127.0.0.1:57349/mcp
```

**Cursor** — add this to `~/.cursor/mcp.json`:

```json
{
  "mcpServers": {
    "opentune": {
      "type": "http",
      "url": "http://127.0.0.1:57349/mcp"
    }
  }
}
```

**Claude Desktop** — install Node.js and add this to the local `claude_desktop_config.json` file (Settings → Developer → Edit Config). [`mcp-remote`](https://github.com/geelen/mcp-remote) bridges Claude Desktop's local MCP connection to OpenTune's HTTP endpoint. Restart Claude Desktop after saving.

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

Use a client on the same computer. Browser requests are not accepted; the endpoint requires the exact loopback Host and rejects Origin headers. Any local application that can reach the endpoint can read the listed project metadata and analysis. Turn the server off when not using it. OpenTune does not send this data to the internet, but your MCP client may do so if it uses a cloud model.

## Provide musical context

- **Vocal:** Open the project or DAW session and read/analyze the vocal in OpenTune as usual. Only analysis already available in OpenTune is exposed.
- **Instrumental:** Import your backing mix onto its own track in standalone (like choosing a backing track for Harmony), or put it on a DAW track visible to the ARA document. Use the instrumental's `trackId` from `list_tracks` with `get_inst`. This gives the AI clip names and timeline positions, not raw audio or inferred chords. For a non-ARA plugin instance, only its own capture track is visible.
- **Reference vocal:** In the ARA editor, choose the reference with the existing **Pitch Reference Track** selector. If using the isolated lead, wait for its analysis to finish. Reference F0 and reference comparisons use the selected lead or original, as configured in that editor. A reference should be the same melody on the same timeline; mismatches are not necessarily errors if it is a different performance. There is no pitch-reference selector in standalone.

## Tools

| Tool | What it reads |
| --- | --- |
| `list_tracks` | Tracks and placed clips, IDs, times, and F0 availability |
| `get_inst` | Clip metadata for an existing track, by `trackId` |
| `get_notes` | Placed note bounds, target pitch, original pitch anchor, and pitch correction parameters |
| `get_original_f0` | Original analyzed contour, before pitch shift or correction |
| `get_corrected_f0` | Effective contour after correction and global pitch shift |
| `get_reference` | Selected ARA reference track and clips; pass `clipId` to read a reference contour |
| `get_time_handles` | Manual warp handle IDs and timeline positions |
| `get_cleanup_regions` | Breath and sibilant regions and their current gains |
| `check` | One measurement record per voiced note, including flags and reference deltas where available |

Times are in timeline seconds, including trim, placement, and timing edits. Contours return `[time, Hz]` pairs; `null` frequency means unvoiced. Supply `startSeconds`, `endSeconds`, and `frameHop` (in analysis frames, default 5) to select a contour window and resolution. Contour pages use `limit` (default 400, max 1000) and return `nextStartSeconds` when more frames remain. For tracks, clips and notes, `limit` defaults to 100 (max 200); continue using `trackOffset`, `clipOffset`, or note `offset`. Refresh the track/clip list after changing the arrangement. IDs belong to this session.

`check` compares the body of each placed note with its target, compares the onset and tail to the body, and detects large losses of variation compared with the original F0. If a reference note overlaps or starts nearby, OpenTune also compares the body pitch and onset/offset times. Signed reference deltas are **vocal minus reference**; missing values are `null`. Its thresholds are optional:

| Argument | Default |
| --- | ---: |
| `offPitchCents` | 25 |
| `edgeCents` | 65 |
| `edgeMs` (unvoiced onset/tail gap) | 35 |
| `edgeWindowMs` (capped at one quarter of the note) | 60 |
| `minOriginalVariationCents` | 18 |
| `maxRetainedVariationRatio` | 0.25 |
| `referenceCents` | 35 |
| `referenceMs` | 45 |
| `referenceMatchMs` (fallback onset proximity) | 180 |

Flags are suggestions for what to listen to, not automatic edits. Intentional scoops, release falls, vibrato, or different phrasing may be flagged.

## Let a local client edit notes

The endpoint is read-only by default. To opt in to editing, enable **Allow edits** in **Preferences → MCP**. This is a separate saved permission, off by default. While it is on, any local client that can reach the endpoint can edit without per-change confirmation. Turn it off to hide and disable the edit tool without affecting the read tools.

Call `get_notes` for the analyzed clip's `editRevision` and zero-based `noteIndex` values. Pass that revision and the `clipId` to `edit_notes`, with 1–32 operations for that clip:

| Operation (`op`) | Fields in addition to `noteIndex` |
| --- | --- |
| `set_target_pitch` | `targetMidi` (0–127, fractional values allowed) |
| `set_note_bounds` | `startSeconds`, `endSeconds`, or both |
| `split_note` | `splitSeconds` |
| `merge_notes` | `nextNoteIndex` (the touching note to its right) |
| `set_correction_strength` | `retuneSpeed`: 0–1 correction strength (the UI's Retune Speed) |
| `set_note_parameters` | One or more of `retuneSpeed` (0–1), `vibratoDepth` (0–100), `vibratoRateHz` (3–12), `pitchDriftScale` (1 = unchanged, 0 = flat, negative = inverted), `flexTuneCents` (0–200), `humanize` (0–1) |
| `set_pitch_transition` | `durationSeconds` (0–0.5 or null to reset); applies to the transition into the next note |
| `reset_drawn_pitch` | Rebuild this note's correction without freehand or line-anchor pitch |

Use timeline seconds. A split must leave at least 20 ms on each side in source time. Indices refer to the original notes for that revision; a note replaced by a split or merge cannot be used again in the same call. Refresh `get_notes` after any arrangement or note change and before editing new split or merged notes.

If any operation is invalid, none are applied. Each successful call that changes anything creates one undo step named **AI (MCP): edit_notes**. The response contains before/after note records, a fresh `editRevision`, and `check` measurements at the default thresholds for the edited notes.

`edit_clip` takes one operation per call, with the same `clipId` and fresh `editRevision`:

| Operation | Inputs in addition to `op`, `clipId`, and `editRevision` |
| --- | --- |
| `draw_pitch` | `startSeconds`, `endSeconds`, and 2–256 ordered `points` of `{timeSeconds, pitchHz}`. The first and last points must match the range endpoints. Uses log-pitch interpolation; unvoiced frames stay unvoiced. |
| `draw_line_anchors` | Same fields, exactly two points. Uses the editor's semitone-snapped anchors and Retune Speed. OpenTune and Mix modes. |
| `draw_note` | `startSeconds`, `endSeconds`, `pitchHz`. OpenTune and Mix modes. |
| `erase` | `startSeconds`, `endSeconds`, and optional overlapping `noteIndices`. Like the eraser, this can clear original F0 as well as corrections. |
| `delete_notes`, `restore_notes` | `noteIndices` |
| `reset_note_edits` | `noteIndices` and `field` (`pitch`, `modulation`, `drift`, `transition`, or `all`). Mirrors the piano-roll Reset menu; `all` also resets the selected notes' timing and drawn pitch. |
| `paste_notes` | `noteIndices` to copy within this clip, and destination `startSeconds` |
| `set_note_gain`, `reset_note_gain` | `noteIndices` and `deltaDb`, or a single `noteIndex` to reset |
| `set_note_eq` | `noteIndices` and `eq` (same shape as returned by `get_notes`; null removes EQ) |
| `set_pitch_shift` | One or more of `semitones`, `cents`, `formantSemitones` (integers; omitted fields are preserved) |
| `set_curve_parameter` | `startSeconds`, `endSeconds`, `parameter` (`retuneSpeed`, `vibratoDepth`, or `vibratoRateHz`), and `value` |
| `resegment_notes` | `startSeconds`, `endSeconds`, and `noteSplitCents` (0–200) |
| `snap_notes` | `noteIndices`, `root` (0–11, C = 0), and `scale` |
| `set_cleanup_gain` | `kind` (`breath` or `sibilant`), `gainDb` (−36 to 0), and optional `regionIndex` from `get_cleanup_regions`; omit it to change all matching visible regions |
| `insert_time_handle`, `move_time_handle`, `delete_time_handle` | `timeSeconds` to insert, `handleId` and `timeSeconds` to move, or `handleId` to delete |
| `warp_note_boundary`, `reset_note_timing` | `noteIndex`, `edge` (`start` or `end`), and `timeSeconds` to warp, or `noteIndices` to reset |
| `reset_timing`, `delete_all_time_handles` | No extra fields |

Automatic timing alignment is not exposed. The manual timing calls only change positions or handles you explicitly specify. To undo or redo, first call `edit_history` with `{"op":"list"}`, then pass `op: "undo"` or `"redo"` with the matching `expectedId`. This is the same history used by the editor, including manual UI changes.

For reference-guided correction, ask the AI to read `get_inst` for placement context, read `get_reference` for the chosen vocal contour (`variant` is `original` or `isolated_lead` when available), compare the target with `check`, then make explicit pitch edits and check the result again. The instrumental tool does not listen to the backing audio or extract chords.
