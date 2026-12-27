//////////////////////////////////////////////////////////////////////
// This file is part of Remere's Map Editor
//////////////////////////////////////////////////////////////////////
// Remere's Map Editor is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// Remere's Map Editor is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <http://www.gnu.org/licenses/>.
//////////////////////////////////////////////////////////////////////

#ifndef RME_MAP_DRAWER_H_
#define RME_MAP_DRAWER_H_

#include <string>
#include <sstream>
#include <vector>
#include <array>
#include <limits>
#include <unordered_set>
#include <unordered_map>
#include <memory>
#include <fstream>
#include "gl_renderer.h"
#include "minimap_page_cache.h"
#include "map_chunk_revision.h"
#include "map_chunk_geometry_cache.h"
#include "map_chunk_render_cache.h"
#include "tile.h"

class EditorResourceSession;

class GameSprite;
enum FrameGroupType : int;

struct MapTooltip {
	MapTooltip(int x, int y, std::string text, uint8_t r, uint8_t g, uint8_t b) :
		x(x), y(y), text(std::move(text)), r(r), g(g), b(b) { }

	void checkLineEnding() {
		if (!text.empty() && text.back() == '\n') {
			text.resize(text.size() - 1);
		}
	}

	int x, y;
	std::string text;
	uint8_t r, g, b;
};

// Storage during drawing, for option caching
struct DrawingOptions {
	DrawingOptions();

	void SetIngame();
	void SetDefault();
	bool isOnlyColors() const noexcept;
	bool isTooltips() const noexcept;
	bool isDrawLight() const noexcept;

	bool transparent_floors;
	bool transparent_items;
	bool show_ingame_box;
	bool show_lights;
	bool show_light_str;
	bool show_tech_items;
	bool show_waypoints;
	bool ingame;
	bool dragging;

	int show_grid;
	bool show_all_floors;
	bool show_creatures;
	bool show_creature_names;
	bool show_spawns;
	bool show_houses;
	bool show_shade;
	bool show_special_tiles;
	bool show_zone_areas;
	bool show_items;
	unsigned int active_zone_id;

	bool highlight_items;
	bool highlight_locked_doors;
	bool show_blocking;
	bool show_tooltips;
	bool show_container_preview;
	bool show_performance_stats;
	bool show_as_minimap;
	bool show_only_colors;
	bool show_only_modified;
	bool show_preview;
	bool show_hooks;
	bool hide_items_when_zoomed;
	bool show_towns;
	bool always_show_zones;
	bool extended_house_shader;

	bool experimental_fog;

	bool use_fbo_scene_cache = false;
	int post_process_effect = 0;
};

class MapCanvas;
class LightDrawer;

struct FinderPosition {
	FinderPosition() :
		x(0), y(0), z(0) { }
	FinderPosition(int _x, int _y, int _z) :
		x(_x), y(_y), z(_z) { }
	int x, y, z;

	bool operator==(const FinderPosition& other) const {
		return x == other.x && y == other.y && z == other.z;
	}

	uint64_t distanceSquared(const FinderPosition& b) const {
		const int64_t dx = x - b.x;
		const int64_t dy = y - b.y;
		return static_cast<uint64_t>(dx * dx + dy * dy);
	}

	struct Hash {
		size_t operator()(const FinderPosition& p) const {
			return static_cast<size_t>(p.x) ^ (static_cast<size_t>(p.y) << 16) ^ (static_cast<size_t>(p.z) << 28);
		}
	};
};

class ZoneFinder {
private:
	std::unordered_set<FinderPosition, FinderPosition::Hash> positions;
	std::vector<std::vector<FinderPosition>> zones;
	std::unordered_set<FinderPosition, FinderPosition::Hash> visited;

	bool isValid(const FinderPosition& pos) {
		return positions.find(pos) != positions.end() && visited.find(pos) == visited.end();
	}

	void dfs(const FinderPosition& pos, std::vector<FinderPosition>& zone) {
		if (visited.find(pos) != visited.end()) {
			return;
		}

		visited.insert(pos);
		zone.push_back(pos);

		const FinderPosition neighbors[] = {
			{ pos.x + 1, pos.y, pos.z },
			{ pos.x - 1, pos.y, pos.z },
			{ pos.x, pos.y + 1, pos.z },
			{ pos.x, pos.y - 1, pos.z }
		};

		for (const auto& next : neighbors) {
			if (isValid(next)) {
				dfs(next, zone);
			}
		}
	}

public:
	ZoneFinder(const std::vector<FinderPosition>& inputPositions) {
		positions.reserve(inputPositions.size());
		visited.reserve(inputPositions.size());
		positions.insert(inputPositions.begin(), inputPositions.end());
	}

	const std::vector<std::vector<FinderPosition>>& findZones() {
		zones.reserve(positions.size());
		for (const auto& pos : positions) {
			if (visited.find(pos) == visited.end()) {
				std::vector<FinderPosition> zone;
				dfs(pos, zone);
				zones.push_back(zone);
			}
		}

		return zones;
	}

	FinderPosition findClosestToCenter(const std::vector<FinderPosition>& zone) {
		FinderPosition centroid = { 0, 0, 0 };
		for (const auto& pos : zone) {
			centroid.x += pos.x;
			centroid.y += pos.y;
			centroid.z += pos.z;
		}

		centroid.x /= zone.size();
		centroid.y /= zone.size();
		centroid.z /= zone.size();

		uint64_t minDistance = std::numeric_limits<uint64_t>::max();
		FinderPosition closestPosition;
		for (const auto& pos : zone) {
			const uint64_t dist = pos.distanceSquared(centroid);
			if (dist < minDistance) {
				minDistance = dist;
				closestPosition = pos;
			}
		}

		return closestPosition;
	}
};

class MapDrawer {
	MapCanvas* canvas;
	Editor& editor;
	DrawingOptions options;
	std::shared_ptr<LightDrawer> light_drawer;
	std::unique_ptr<GLRenderer> renderer = std::make_unique<GLRenderer>();
	MinimapPageCache minimap_page_cache;
	MapChunkGeometryCache chunk_geometry_cache;
	MapChunkRenderCache chunk_render_cache { *renderer };
	bool gpu_ground_enabled = false;
	bool cpu_geometry_enabled = false;
	double ground_draw_ms = 0;
	std::ofstream geometry_trace;
	size_t geometry_trace_rows = 0;
	std::chrono::steady_clock::time_point frame_started;
	std::chrono::steady_clock::time_point previous_frame_started;
	double frame_interval_ms = 0;
	bool scene_drawn_this_frame = false;
	bool frame_started_valid = false;

	float zoom;

	uint32_t current_house_id;

	int mouse_map_x, mouse_map_y;
	int start_x, start_y, start_z;
	int end_x, end_y, end_z, superend_z;
	int view_scroll_x, view_scroll_y;
	int screensize_x, screensize_y;
	int tile_size;
	int floor;

	static constexpr float FAR_ZOOM_THRESHOLD = 6.0f;
	static constexpr long VIEWPORT_SETTLE_DELAY_MS = 200;
	bool medium_zoom_mode = false;
	bool far_zoom_mode = false;

	bool scene_dirty = true;
	bool input_view_initialized = false;
	float last_input_zoom = -1.0f;
	int last_input_scroll_x = 0;
	int last_input_scroll_y = 0;
	wxStopWatch viewport_settle_timer;
	bool viewport_settle_pending = false;

	bool cached_scene_initialized = false;
	float cached_scene_zoom = -1.0f;
	int cached_scroll_x = 0;
	int cached_scroll_y = 0;
	int cached_floor = -1;
	int cached_start_z = -1;
	int cached_screensize_x = -1;
	int cached_screensize_y = -1;

protected:
	std::unordered_map<unsigned int, std::vector<FinderPosition>> zoneTiles;
	std::vector<MapTooltip> tooltips;
	struct CreatureNameOverlay {
		int screenx;
		int screeny;
		std::string name;
		bool isNpc;
		int heightOffset;
	};
	std::vector<CreatureNameOverlay> creature_name_overlays;
	struct OverlayTextTexture {
		std::string text;
		int maxWidth, maxHeight, fontPixels;
		wxColour foreground, background;
		GLuint texture;
		int width, height;
	};
	std::vector<OverlayTextTexture> overlay_text_cache;
	size_t overlay_text_cache_bytes = 0;
	const OverlayTextTexture& GetOverlayText(const std::string& text, int maxWidth, int maxHeight);
	void ClearOverlayTextCache();
	void DrawHoverTooltip();
	std::ostringstream tooltip;
	wxStopWatch pos_indicator_timer;
	Position pos_indicator;

	// Performance monitoring
	wxStopWatch perf_update_timer;
	int frame_count = 0;
	double current_fps = 0.0;
	double average_fps = 0.0;
	std::array<double, 60> fps_history {};
	size_t fps_history_size = 0;
	size_t fps_history_index = 0;
	double fps_history_sum = 0.0;
	double current_cpu = 0.0;
	size_t current_ram = 0;
	double last_scene_ms = 0.0;
	size_t visible_tile_count = 0;
	size_t visible_item_count = 0;
	MapChunkRevisionObserver chunk_revision_observer;
	std::weak_ptr<EditorResourceSession> chunk_observed_session;

#ifdef __WINDOWS__
	ULARGE_INTEGER last_cpu_time;
	ULARGE_INTEGER last_sys_time;
	ULARGE_INTEGER last_now_time;
#else
	unsigned long long last_total_time = 0;
	unsigned long long last_process_time = 0;
#endif

public:
	MapDrawer(MapCanvas* canvas);
	~MapDrawer();

	bool dragging;
	bool dragging_draw;

	void SetupVars();
	void SetupGL();
	void Release();
	GLRenderer* getRenderer() const noexcept {
		return renderer.get();
	}
	double getFrameIntervalMs() const {
		return frame_interval_ms;
	}
	double getSceneCpuMs() const {
		return last_scene_ms;
	}
	size_t getGeometryCacheBytes() const {
		return chunk_geometry_cache.getGeometryBytes();
	}
	size_t getRenderCacheBytes() const {
		return chunk_render_cache.getMemoryBytes();
	}

	void Draw();
	void DrawScene();
	void DrawOverlays();
	void DrawMinimapImportOverlay();
	void markDirty();
	void invalidateMinimapPages();
	bool isSceneDirty();
	bool isViewportInteractionActive() const;
	void DrawBackground();
	void DrawMap();
	void DrawMapMinimapPages();
	void DrawDraggingShadow();
	void DrawHigherFloors();
	void DrawSelectionBox();
	void DrawBrush();
	void DrawMultiplayer();
	void DrawIngameBox();
	void DrawGrid();
	void DrawTooltips();
	void DrawPerformanceStats();
	void DrawLight();
	void DrawIngamePreviewPlayer();

	void TakeScreenshot(uint8_t* screenshot_buffer);

	void ShowPositionIndicator(const Position& position);
	long GetPositionIndicatorTime() const {
		const long time = pos_indicator_timer.Time();
		if (time < 3000) {
			return time;
		}
		return 0;
	}

	DrawingOptions& getOptions() {
		return options;
	}

protected:
	void BlitItem(int& screenx, int& screeny, const Tile* tile, Item* item, bool ephemeral = false, int red = 255, int green = 255, int blue = 255, int alpha = 255);
	void BlitItem(int& screenx, int& screeny, const Position& pos, Item* item, bool ephemeral = false, int red = 255, int green = 255, int blue = 255, int alpha = 255, const Tile* tile = nullptr);
	void BlitSpriteType(int screenx, int screeny, uint32_t spriteid, int red = 255, int green = 255, int blue = 255, int alpha = 255);
	void BlitSpriteType(int screenx, int screeny, GameSprite* spr, int red = 255, int green = 255, int blue = 255, int alpha = 255);
	void BlitCreature(int screenx, int screeny, const Creature* c, int red = 255, int green = 255, int blue = 255, int alpha = 255, FrameGroupType group = static_cast<FrameGroupType>(0));
	void BlitCreature(int screenx, int screeny, const Outfit& outfit, Direction dir, int red = 255, int green = 255, int blue = 255, int alpha = 255, int animationFrame = 0, FrameGroupType group = static_cast<FrameGroupType>(0));
	void DrawCreatureName(int screenx, int screeny, const std::string& name, bool isNpc, int heightOffset = 0);
	void DrawCreatureNames();
	void BlitSquare(int sx, int sy, int red, int green, int blue, int alpha, int size = 0);
	void DrawRawBrush(int screenx, int screeny, ItemType* itemType, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha);
	mutable TileReadView tileView;
	void DrawTile(TileLocation* tile, const MapChunkGroundQuad* groundQuad = nullptr, const MapChunkRenderCache::Entry* gpuChunk = nullptr, size_t slot = 0);
	MapChunkGeometry BuildChunkGeometry(const Floor& chunk) const;
	bool BlitCachedGround(int& x, int& y, Item& ground, const MapChunkGroundQuad& quad, int red, int green, int blue, const MapChunkRenderCache::Entry* gpuChunk, size_t slot);
	void DrawBrushIndicator(int x, int y, Brush* brush, uint8_t r, uint8_t g, uint8_t b);
	void DrawHookIndicator(int x, int y, const ItemType& type);
	void DrawIndicator(int x, int y, int indicator, uint8_t r = 255, uint8_t g = 255, uint8_t b = 255, uint8_t a = 255);
	void DrawPositionIndicator(int z);
	void WriteTooltip(Tile* tile, Item* item, std::ostringstream& stream, bool isHouseTile, bool hover = false);
	void WriteTooltip(Waypoint* item, std::ostringstream& stream);
	void MakeTooltip(int screenx, int screeny, const std::string& text, uint8_t r = 255, uint8_t g = 255, uint8_t b = 255);
	void DrawContainerPreview();
	void UpdateRAMUsage();
	void UpdateCPUUsage();
	void AddLight(TileLocation* location);
	void TraceGeometryFrame();

	enum BrushColor {
		COLOR_BRUSH,
		COLOR_HOUSE_BRUSH,
		COLOR_FLAG_BRUSH,
		COLOR_SPAWN_BRUSH,
		COLOR_ERASER,
		COLOR_VALID,
		COLOR_INVALID,
		COLOR_BLANK,
	};

	void getColor(Brush* brush, const Position& position, uint8_t& r, uint8_t& g, uint8_t& b);
	void glBlitTexture(int sx, int sy, int texture_number, int red, int green, int blue, int alpha, bool adjustZoom = false, float u0 = 0.f, float v0 = 0.f, float u1 = 1.f, float v1 = 1.f);
	void glBlitSquare(int sx, int sy, int red, int green, int blue, int alpha, int size = 0);
	void glColor(wxColor color);
	void glColor(BrushColor color);
	void glColorCheck(Brush* brush, const Position& pos);
	void drawRect(int x, int y, int w, int h, const wxColor& color, int width = 1);
	void drawFilledRect(int x, int y, int w, int h, const wxColor& color);
	void glFillQuad(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3);
	GLColor m_brushColor { 255, 255, 255, 128 };
};

#endif
