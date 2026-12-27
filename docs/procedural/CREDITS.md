# Procedural terrain core: credits and provenance

The **Surface** engine of the NexaMap Procedural Map Generator is the terrain core of
[rme-procedural-generator](https://github.com/Sorky96/rme-procedural-generator) by
**Sorky96**, licensed under the GNU General Public License v3.0 or later. NexaMap is
distributed under GPL-3.0-or-later too, so the code is reused under its own license.
Every vendored file keeps its `SPDX-License-Identifier: GPL-3.0-or-later` header.

## What was taken

| NexaMap path | Upstream path | Changes |
|---|---|---|
| `source/procedural/core/*.{h,cpp}` | `source/procedural/core/` | Verbatim, except two portability fixes in `exemplar.cpp` (see below) |
| `tests/procedural/upstream/test_procedural_*.cpp` | `tests/test_procedural_*.cpp` (the 30 tests that only use the core) | None |
| `tests/procedural/upstream/procedural_learned_determinism.cmake` | `tests/procedural_learned_determinism.cmake` | None |
| `tests/procedural/upstream/fixtures/` | `tests/fixtures/procedural/` | None |
| `tests/procedural/upstream/data/` (presets, sample profiles, PROVENANCE.md) | `data/procedural/samples/` | None (test data of `test_procedural_terrain_preset`) |

Upstream commit: `ac48083e4b224b694e7895dfc8b2638518086709` (2026-12-16).

## Local changes to the core

`exemplar.cpp` gets two portability fixes so the core builds with the CI compilers. Re-apply them after an update unless upstream has fixed them:

- The size of the `boundary` array uses `std::tuple_size_v` instead of `offsets.size()`. MSVC 14.44 (Visual Studio 2022) does not accept the member call as a constant expression.
- `std::clamp<size_t>` is called with an explicit type. On 32-bit targets its arguments are `size_t` and `uint64_t`, so deduction fails.

## What was not taken

The upstream `source/procedural/adapter/` and its dialogs are written against the
restructured RME Redux tree (its own item store, map, brush and operation classes),
so they were not copied. NexaMap has its own adapter instead:

- `source/procedural/nexamap_procedural_bridge.{h,cpp}` turns the core's surface
  grids into `ProceduralMap::GenerationPlan` cells and NexaMap map regions into the
  core's `SemanticMap` for style learning;
- `source/procedural_map_apply.{h,cpp}` applies a plan with the workspace brushes as
  one undoable batch, for the generator window and the MCP tools alike.

Neither the renderer nor any other part of RME Redux was imported.

## Updating the core

Copy `source/procedural/core/` and the listed tests from a newer upstream commit,
build `nexamap_procedural_core` and run `ctest -R "^procedural_|nexamap_surface"`.
Record the new commit above.
