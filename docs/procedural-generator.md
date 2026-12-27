# Procedural Map Generator

**Tools > Procedural Map Generator** builds a plan for an area, shows it as a preview
and writes it to the map only when you choose **Apply**. Two engines share the window,
the plan, the validation and the apply step:

| Engine | What it is | Best for |
|---|---|---|
| **Classic (NexaMap)** | NexaMap's own planners | Every preset, multi-floor caves, dungeons, cities |
| **Surface (rme-procedural-generator)** | The terrain core of [rme-procedural-generator](https://github.com/Sorky96/rme-procedural-generator) by Sorky96 ([credits](procedural/CREDITS.md)) | Natural terrain, lakes, rivers, shores, mountains, paths, villages, ruins, and styles learned from your own map |

The MCP tools (see [below](#mcp)) drive the same engines and the same apply code.

## Presets

| Preset | Classic | Surface | Notes on Surface |
|---|:---:|:---:|---|
| Natural Landscape | yes | yes | grass, dirt, rock, lakes, rivers, paths |
| Forest | yes | yes | denser, clumped trees and bushes |
| Mountain | yes | yes | large rock ranges, few lakes |
| Hunting Area | yes | yes | rock outcrops, clumped vegetation, more paths |
| Village | yes | yes | houses (floor + walls + doorway), paths, fords |
| Desert | yes | yes | no water; sand brushes are chosen for the Base role |
| Snow Area | yes | yes | snow and ice brushes are chosen by name |
| Swamp | yes | yes | many meandering rivers and ponds, trees in water |
| Island | yes | yes | open sea around the land, wide shores (beaches) |
| Coastline | yes | yes | sea on part of the area, beaches |
| River | yes | yes | many meandering rivers, fords |
| Ruins | yes | yes | ruined buildings (walls with gaps, no doors) |
| Custom | yes | yes | your own or learned settings |
| Cave | yes | no | use Classic (multi-floor rock caves) |
| Dungeon | yes | no | use Classic (rooms and corridors) |
| City | yes | no | use Classic (road grid and blocks) |

"Continent" maps are a Natural Landscape or Coastline over a large area (generated in
chunks, see [Large areas](#large-areas)).

The look of every preset comes from **your workspace's brushes**: the Materials tab maps
each role (Base, Secondary, Water, Path, Rock, Accent, wall, decoration, tree, bush,
stone, transition) to a loaded brush. No item ID is hard-coded, so custom clients such as
DBO Vortex (TFS 1.8, protocol 8.60, custom `items.otb`/`items.xml`, `Tibia.dat`/`.spr`,
OTFI) work with their own brushes. Borders and walls are drawn by those brushes'
autoborder and wall rules (`borderize`/`wallize`), never by invented rules.

## Learning a style from your map

1. On **Area**, set the rectangle to learn from: one floor 0–7, up to 512 × 512 tiles,
   with at least 1,024 tiles of recognised natural ground.
2. Choose the **Surface** engine and **Learn Style from Area...** on the Preset tab.
3. Confirm that you may use the map as a style source.

Learning runs in the background (Cancel stops it) and reads only the area you chose. It
keeps **statistics, not tiles**:

- the share of each terrain class;
- how classes border each other;
- how large the patches, lakes and rock ranges are;
- the vegetation rates;
- the brushes used most for grass, dirt, rock, shore, water, trees, bushes and stones.

A generated area is a new layout with similar proportions, not a copy. The learned
brushes are selected on the Materials tab.

Grounds are classified by their brush names (grass, dirt, sand, mountain, water...). A
ground the learner cannot classify is listed under the learned summary. If it matters,
pick the role's brush by hand in **Materials**.

Then set the Area to where the new terrain should go, keep the learned style and choose
**Generate Preview**. **Forget Learned Style** returns to the preset's settings.

## Safety

- **Preview never touches the map.** The plan is built on a worker thread from a copy of
  the area's mask. Cancel and closing the window stop it.
- **Fill empty areas by default:** use the replacement mode *Empty tiles only* to
  generate only where there is nothing yet. The other modes change existing tiles and ask
  for confirmation when they would remove objects.
- **Protected content is never changed:**
  - houses and house exits;
  - spawns and creatures/NPCs;
  - waypoints and towns;
  - zones and map flags;
  - teleports, depots and doors;
  - items with an action or unique ID;
  - items with custom attributes;
  - non-empty containers.

  These tiles are holes in the plan, and Apply skips them again.
- **Revalidation before Apply:**
  - the area must still be inside the map;
  - no protected content may have appeared since the preview;
  - every selected brush must still be loaded by the active workspace.
- **One undo step, all or nothing.** Apply is one batch (grounds, borders, walls, objects).
  Any failure rolls back every phase that was already committed. Undo and Redo restore
  the area exactly. The batch is subject to the normal undo memory limit.

## Large areas

One plan holds at most 4,000,000 cells (2000 × 2000 on one floor). Larger maps are
generated as adjacent chunks with the same seed. The Surface core's noise depends on
absolute coordinates, so chunks mostly continue each other. Lakes and rivers can still
end at a chunk seam: on a 4 × 1024 test strip, 88.7% of the seam tiles matched, against
97.0% for neighbouring tiles inside one chunk.

## MCP

All MCP generation tools read and write through the code the window uses:

| Tool | Writes? | Purpose |
|---|:---:|---|
| `procedural_presets` | no | presets per engine, Surface defaults, modes, limits |
| `procedural_analyze_region` | no | grounds with their class, vegetation, walls, borders of a region |
| `procedural_learn_style` | no | learn a style from a region (`confirmRights: true`); stored for `style: "learned"` |
| `procedural_generate` | no | build a preview plan in the background; returns `previewId` |
| `procedural_status` | no | progress, stage, plan summary, issues |
| `procedural_preview` | no | the plan as a character map (up to 128 × 128) |
| `procedural_cancel` | no | stop a preview and free it |
| `procedural_validate` | no | brushes, map identity, protected content, apply impact |
| `procedural_apply` | yes | apply after checking `planHash`, `mapSessionId` and `workspaceGeneration`; one undo step |

`editor_action` with `action: "undo"` reverts an applied preview completely. Generating
anything but *empty_tiles_only* needs `allowOverwrite: true`, and Apply asks the user
when existing grounds or objects would be replaced.

## Limits

- The Surface engine plans one floor at a time. Its cave entrances, upper storeys and
  building dungeons are off, because the NexaMap plan does not carry them. For caves and
  dungeons, use the Classic engine.
- Village doors are left as open doorways. Door items are protected content in NexaMap,
  and the generator does not place them.
- Surface bridges are drawn with the Path brush.
- Learning reads one rectangle of up to 512 × 512 tiles on floors 0–7.
