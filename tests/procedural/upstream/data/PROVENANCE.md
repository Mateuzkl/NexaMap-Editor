# G9 sample provenance

All source maps were generated from empty maps in RME Redux. The source maps were used only to
learn these workflow examples. Each user can learn a profile from their own maps.

Tool commit `4a14eeae1d30c515b6358c765495aebc5bb9efbc`. Client 10.98 (`1098-BlackTek`).

- `items.otb` SHA-256 `9f73f8bf0d5799cd7caef1b37ec979a14fcaa52405127c7838a13b32ab1a67ee`
- `Tibia.dat` SHA-256 `14bc3d04b8167744e3207a09da1ae1fecb89d4222e50ed93850defee032458cb`

| Profile | Source | Requested seed | Validated seed | Area |
|---|---|---:|---:|---|
| `sample-temperate` | Generated Temperate map | 1729 | 1729 | 512 × 512 |
| `sample-snow` | Generated Snow map | 1730 | 1730 | 512 × 512 |

Both source maps use Natural surface at (100, 100, 7), one candidate and reachability
repair. The probe tries a fixed list of path, building and access settings at the
requested seed and keeps the first placeable Preview.

| Source | Path length | Building density | Ford length | Rock passes |
|---|---:|---:|---:|---|
| Temperate | 40 | 30 | 0 | false |
| Snow | 400 | 6 | 256 | true |

Learning reads two 128 × 128 samples starting at (100, 100, 7) and (356, 356, 7),
with permission checked. The Snow samples assign walkable snow
to the primary land class (Grass) in the learning dialog's ground mapping.

The five biome presets were saved in Generate Area with seed 1729 and a 256 × 256 area.
`multi-floor` selects `sample-temperate` and enables caves, dungeons, upper storeys,
walls, doors and reachability repair. The preset files record the dialog settings.

`demo.otbm` uses `sample-temperate` and `multi-floor` at (100, 100, 7), 256 × 256.
Requested seed 1729, validated seed 1729. Preview fingerprint `3b7f7ce8935aed0c6d503f2d6cef0ddadb131f3d6317d0bc00000000000000000000000000000000`.
The probe saved through the editor, reopened the OTBM and compared every tile in the
area on all 16 floors. The packaged empty companion XMLs carry a generated-demo
provenance comment.

The [verification workflow](../../../docs/procedural/G9_SAMPLES.md#regenerate-and-verify)
checks each populated demo floor and the four learning rectangles against the
private reference corpus.
