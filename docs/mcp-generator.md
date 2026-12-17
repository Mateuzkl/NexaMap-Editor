# Natural-language map generation

## Generate inside NexaMap

The native procedural generator already provides a prompt-like workflow without an external AI service:

1. Select the exact map area.
2. Open **Tools > Procedural Map Generator**.
3. On **Preset**, write a description in **Generation Brief**.
4. Choose **Interpret Brief** and review the structured settings.
5. Choose **Generate Preview**.
6. Review **Preview** and **Validation**.
7. Choose **Apply** only when the result is acceptable.

Apply is one undoable editor transaction and keeps protected gameplay content out of the generated mask.

## Generate through an AI agent

Open **Tools > MCP Server**, enable the endpoint, turn on **Allow write operations**, and use **Copy Codex Command** or **Copy JSON Config**. Write the natural-language request in the connected AI client's chat—not in the MCP log.

The connected agent can call `generator_open` with the prompt and the current `mapSessionId`. It needs write permission because it opens a dialog, and only one generator can be open at a time. MCP calls that need the editor are refused until the dialog closes. NexaMap then opens the native selected-area generator with that brief filled in. When the map is empty and no tiles can be selected yet, the agent can supply `width` and `height` for an explicit rectangle (50×50 by default). The user chooses **Interpret Brief**, verifies the active-client materials, creates the preview, and explicitly chooses **Apply**.

The intended agent workflow is selection inspection, active-resource discovery, plan, preview, explicit apply, render, and validation. The agent can also generate without the dialog through the `procedural_*` tools (below); `procedural_apply` is the only one that writes. Write permission is off on every launch.

## Generate directly through MCP

The `procedural_*` tools run the generator without the dialog, through the same engine,
validation and apply code (see [procedural-generator.md](procedural-generator.md)):

1. `procedural_presets` lists the presets and which engine supports each one.
2. Optionally, `procedural_analyze_region` and `procedural_learn_style` (with
   `confirmRights: true`) learn a style from an area of the open map.
3. `procedural_generate` with the area, preset, seed, `engine` and `style`
   (`"preset"`, `"learned"` or explicit values) returns a `previewId`. The default
   `replacementMode` is `empty_tiles_only`. Any other mode needs `allowOverwrite: true`.
4. Poll `procedural_status`, and look at the result with `procedural_preview`.
   `procedural_cancel` stops the preview and frees it.
5. `procedural_validate` with the brushes for each role reports missing brushes,
   protected content and the apply impact. Roles you leave out use the learned style's
   brushes.
6. `procedural_apply` (write permission) with the `planHash`, `mapSessionId` and `workspaceGeneration` from the status, after a `procedural_validate` that returned `ok: true` with the same brushes. Use
   `editor_action` with `undo` to revert the whole change.
