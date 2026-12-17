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

#include "main.h"
#include <atomic>
#include <chrono>

#include <wx/dir.h>
#include <wx/file.h>
#include <nlohmann/json.hpp>
#include <fstream>

#include "items.h"
#include "creatures.h"

#include "gui.h"
#include "materials.h"
#include "brush.h"
#include "creature_brush.h"
#include "raw_brush.h"
#include "client_assets.h"
#include "item_id_mapping.h"
#include "workspace_session.h"
#include "path_encoding.h"

#include <limits>

namespace {
	using SmartOverrideMap = std::unordered_map<uint32_t, std::pair<uint32_t, SmartPalette::Category>>;

	// Reads the shared override file. A missing file is an empty set.
	bool ReadSmartOverrides(const std::filesystem::path& path, SmartOverrideMap& overrides, std::string& error) {
		overrides.clear();
		std::error_code exists;
		if (!std::filesystem::exists(path, exists)) {
			if (exists) {
				error = exists.message();
				return false;
			}
			return true;
		}
		std::ifstream input(path, std::ios::binary);
		try {
			const auto entries = nlohmann::json::parse(input);
			if (!entries.is_array()) {
				throw std::runtime_error("expected a list of overrides");
			}
			for (const auto& entry : entries) {
				const auto category = entry.at("category").get<size_t>();
				const auto id = entry.at("itemId").get<uint64_t>();
				const auto clientId = entry.at("clientId").get<uint64_t>();
				if (id == 0 || id > UINT32_MAX || clientId > UINT32_MAX || category >= SmartPalette::Count) {
					throw std::runtime_error("invalid item, client appearance or category");
				}
				overrides[static_cast<uint32_t>(id)] = { static_cast<uint32_t>(clientId), static_cast<SmartPalette::Category>(category) };
			}
		} catch (const std::exception& e) {
			overrides.clear();
			error = e.what();
			return false;
		}
		return true;
	}

	// Serialises writers of one override file across editor tabs and processes.
	// The lock file is created exclusively; a lock left by a crashed process is
	// taken over once it is older than any save could last.
	class SmartOverrideFileLock {
	public:
		explicit SmartOverrideFileLock(const std::filesystem::path& target) :
			path(target.string() + ".lock") {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (true) {
				wxFile file;
				if (file.Create(wxstr(PathEncoding::ToUtf8(path)), false)) {
					locked = true;
					return;
				}
				std::error_code error;
				const auto written = std::filesystem::last_write_time(path, error);
				if (!error && std::filesystem::file_time_type::clock::now() - written > std::chrono::seconds(30)) {
					std::filesystem::remove(path, error);
					continue;
				}
				if (std::chrono::steady_clock::now() >= deadline) {
					return;
				}
				wxMilliSleep(20);
			}
		}
		~SmartOverrideFileLock() {
			if (locked) {
				std::error_code error;
				std::filesystem::remove(path, error);
			}
		}
		SmartOverrideFileLock(const SmartOverrideFileLock&) = delete;
		SmartOverrideFileLock& operator=(const SmartOverrideFileLock&) = delete;

		bool isLocked() const {
			return locked;
		}

	private:
		std::filesystem::path path;
		bool locked = false;
	};

	struct MaterialIdTranslationStats {
		uint64_t translated = 0;
		uint64_t missing = 0;
	};

	void TranslateItemAttribute(pugi::xml_node node, const char* attributeName, MaterialIdTranslationStats& stats) {
		pugi::xml_attribute attribute = node.attribute(attributeName);
		if (!attribute) {
			return;
		}
		const uint32_t raw = attribute.as_uint();
		if (raw == 0 || raw > std::numeric_limits<uint16_t>::max()) {
			return;
		}
		const ItemIdMapping::Result mapping = ItemIdMapping::serverToClient(static_cast<uint16_t>(raw));
		if (!mapping.found) {
			++stats.missing;
			return;
		}
		attribute.set_value(mapping.converted);
		stats.translated += mapping.converted != raw ? 1 : 0;
	}

	void TranslateMaterialNode(pugi::xml_node node, MaterialIdTranslationStats& stats) {
		const std::string nodeName = as_lower_str(node.name());
		if (nodeName != "metaitem") {
			if (nodeName == "item" || nodeName == "door" || nodeName == "match_item" || nodeName == "replace_item") {
				TranslateItemAttribute(node, "id", stats);
			}
			if (nodeName == "replace_item" || nodeName == "replace_border") {
				TranslateItemAttribute(node, "with", stats);
			}
		}
		TranslateItemAttribute(node, "item", stats);
		TranslateItemAttribute(node, "server_lookid", stats);
		TranslateItemAttribute(node, "afteritem", stats);
		TranslateItemAttribute(node, "ground_equivalent", stats);

		for (pugi::xml_node child = node.first_child(); child;) {
			pugi::xml_node next = child.next_sibling();
			if (as_lower_str(child.name()) == "item" && child.attribute("fromid")) {
				const uint32_t fromId = child.attribute("fromid").as_uint();
				const uint32_t toId = std::max(fromId, child.attribute("toid").as_uint(fromId));
				for (uint32_t sourceId = fromId; sourceId <= toId && sourceId <= std::numeric_limits<uint16_t>::max(); ++sourceId) {
					pugi::xml_node expanded = node.insert_copy_before(child, child);
					expanded.remove_attribute("fromid");
					expanded.remove_attribute("toid");
					pugi::xml_attribute id = expanded.attribute("id");
					if (!id) {
						id = expanded.append_attribute("id");
					}
					id.set_value(sourceId);
					TranslateMaterialNode(expanded, stats);
				}
				node.remove_child(child);
			} else {
				TranslateMaterialNode(child, stats);
			}
			child = next;
		}
	}

	bool MaterialWord(std::string_view name, std::string_view word) {
		for (size_t at = name.find(word); at != std::string_view::npos; at = name.find(word, at + word.size())) {
			const auto letter = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
			if ((!at || !letter(name[at - 1])) && (at + word.size() == name.size() || !letter(name[at + word.size()]))) {
				return true;
			}
		}
		return false;
	}

	std::string SmartWorkspaceKey() {
		const auto server = PathEncoding::ToUtf8(g_workspace.getServer().rootPath.lexically_normal());
		const auto client = g_workspace.getClient().rootPath.ToStdString(wxConvUTF8);
		uint64_t id = 14695981039346656037ULL;
		for (const unsigned char byte : server + '\n' + client) {
			id = (id ^ byte) * 1099511628211ULL;
		}
		return std::to_string(id);
	}
}

Materials g_materials;

Materials::Materials() {
	// Every Materials instance starts with a process-unique revision so caches
	// keyed on it (global palette search) never match another session.
	bumpPaletteRevision();
}

Materials::~Materials() {
	clear();
}

void Materials::clear() {
	for (auto iter = tilesets.begin(); iter != tilesets.end(); ++iter) {
		delete iter->second;
	}

	for (auto iter = extensions.begin(); iter != extensions.end(); ++iter) {
		delete *iter;
	}

	tilesets.clear();
	extensions.clear();
	invalidateOtherTileset();
	smartPaletteNames.clear();
	smartPaletteCounts.fill(0);
	smartOverrides.clear();
	smartOverridesPath.clear();
	bumpPaletteRevision();
}

void Materials::bumpPaletteRevision() {
	static std::atomic<uint64_t> nextRevision { 0 };
	paletteRevision = ++nextRevision;
}

void Materials::swap(Materials& other) noexcept {
	tilesets.swap(other.tilesets);
	extensions.swap(other.extensions);
	std::swap(modified, other.modified);
	std::swap(other_tileset_creature_count, other.other_tileset_creature_count);
	std::swap(other_tileset_item_revision, other.other_tileset_item_revision);
	std::swap(other_tileset_creature_revision, other.other_tileset_creature_revision);
	std::swap(other_tileset_valid, other.other_tileset_valid);
	std::swap(paletteRevision, other.paletteRevision);
	smartPaletteNames.swap(other.smartPaletteNames);
	smartPaletteCounts.swap(other.smartPaletteCounts);
	smartOverrides.swap(other.smartOverrides);
	smartOverridesPath.swap(other.smartOverridesPath);
}

SmartPalette::Classification Materials::classifyAsset(const ItemType& item) const {
	using namespace SmartPalette;
	if (auto it = smartOverrides.find(item.id); it != smartOverrides.end() && it->second.first == item.clientID) {
		return { it->second.second, "workspace override" };
	}
	if (!item.clientID || !item.sprite || !item.sprite->hasUsableImage(g_gui.gfx)) {
		return { Uncategorized, "missing client appearance or sprite reference" };
	}

	const std::string name = as_lower_str(item.name);
	const auto named = [&name](std::string_view word) { return MaterialWord(name, word); };
	if (item.isTeleport()) {
		return { Teleports, "item type" };
	}
	if (item.isContainer() || item.isDepot()) {
		return { Containers, "item type" };
	}
	if (item.isDoor() || item.isBrushDoor) {
		return named("window") ? Classification { Windows, "opening metadata and name" } : Classification { Doors, "door metadata" };
	}
	if (item.isFloorChange() && (named("stairs") || named("stair") || named("staircase") || named("ladder") || named("ramp"))) {
		return { Stairs, "floor-change metadata and name" };
	}
	if (item.isGroundTile() && item.isWall) {
		return { Uncategorized, "conflicting ground and wall metadata" };
	}
	if (item.isBorder) {
		return { Borders, "border metadata" };
	}
	if (item.isGroundTile()) {
		if (named("water") || named("river")) {
			return { Water, "ground metadata and name" };
		}
		if (named("mountain") || named("cliff")) {
			return { Mountains, "ground metadata and name" };
		}
		if (named("grass") || named("sand") || named("dirt") || named("snow") || named("mud")) {
			return { Nature, "ground metadata and name" };
		}
		if (named("ornamented") || named("mosaic") || named("marble") || named("tiled")) {
			return { Ornamented, "ground metadata and name" };
		}
		return { Grounds, "ground metadata" };
	}
	if (item.isWall || (!item.moveable && (item.hookEast || item.hookSouth) && named("wall"))) {
		return { Walls, "wall or hook metadata" };
	}
	if (item.isTable || (!item.moveable && named("table"))) {
		return { Tables, "table metadata or stationary named item" };
	}
	if (item.isCarpet || (!item.moveable && (named("carpet") || named("rug")))) {
		return { Carpets, "carpet metadata or stationary named item" };
	}
	if (item.isBed() || (!item.moveable && (named("chair") || named("bench") || named("shelf")))) {
		return { Furniture, "furniture metadata or stationary named item" };
	}
	if (item.weapon_type || item.armor > 0) {
		return { Equipment, "weapon or armor metadata" };
	}
	if (!item.moveable && named("window")) {
		return { Windows, "stationary named item" };
	}
	if (!item.moveable && named("roof")) {
		return { Roofs, "stationary named item" };
	}
	if (!item.moveable && (named("mountain") || named("cliff"))) {
		return { Mountains, "stationary named item" };
	}
	if (!item.moveable && (named("tree") || named("bush") || named("flower") || named("plant"))) {
		return { Vegetation, "stationary named item" };
	}
	if (item.doodad_brush) {
		return { Doodads, "existing doodad material" };
	}
	return {};
}

void Materials::loadSmartPaletteOverrides(wxArrayString& warnings) {
	smartOverrides.clear();
	const auto local = PathEncoding::FromUtf8(GUI::GetLocalDataDirectory().ToStdString(wxConvUTF8));
	smartOverridesPath = local / ("smart-palettes-" + SmartWorkspaceKey() + ".json");
	std::string error;
	if (!ReadSmartOverrides(smartOverridesPath, smartOverrides, error)) {
		// Keep the path cleared so a later save cannot replace a file this
		// session could not read.
		smartOverridesPath.clear();
		warnings.push_back("Could not read workspace palette overrides: " + wxString::FromUTF8(error));
	}
}

bool Materials::setSmartPaletteOverride(uint32_t itemId, SmartPalette::Category category, wxString& error) {
	const ItemType& item = g_items[itemId];
	if (!item.id || item.isMetaItem() || category >= SmartPalette::Count || smartOverridesPath.empty()) {
		error = "The item, category or workspace override file is unavailable.";
		return false;
	}
	// Another tab or process may have saved since this session read the file.
	// Merge with what is on disk under the lock so neither change is lost.
	const SmartOverrideFileLock lock(smartOverridesPath);
	if (!lock.isLocked()) {
		error = "The workspace palette override file is busy in another editor.";
		return false;
	}
	SmartOverrideMap updated;
	std::string readError;
	if (!ReadSmartOverrides(smartOverridesPath, updated, readError)) {
		error = "Could not read the saved workspace palette overrides: " + wxString::FromUTF8(readError);
		return false;
	}
	updated[itemId] = { item.clientID, category };
	nlohmann::json entries = nlohmann::json::array();
	for (const auto& [id, entry] : updated) {
		entries.push_back({ { "itemId", id }, { "clientId", entry.first }, { "category", entry.second } });
	}
	wxTempFile output(wxstr(PathEncoding::ToUtf8(smartOverridesPath)));
	const std::string data = entries.dump(2) + "\n";
	if (!output.IsOpened() || !output.Write(data.data(), data.size()) || !output.Commit()) {
		error = "Could not save the workspace palette override.";
		return false;
	}
	smartOverrides.swap(updated);
	buildSmartPalettes();
	return true;
}

void Materials::buildSmartPalettes() {
	using namespace SmartPalette;
	if (smartPaletteNames.empty()) {
		for (const auto label : names) {
			std::string name = "Smart - " + std::string(label);
			while (tilesets.count(name)) {
				name += " (assets)";
			}
			smartPaletteNames.push_back(std::move(name));
		}
	}
	std::array<TilesetCategory*, Count> categories {};
	smartPaletteCounts.fill(0);
	for (size_t i = 0; i < Count; ++i) {
		const auto& name = smartPaletteNames[i];
		Tileset*& tileset = tilesets[name];
		if (!tileset) {
			tileset = newd Tileset(g_brushes, name);
		}
		categories[i] = tileset->getCategory(TILESET_RAW);
		categories[i]->brushlist.clear();
	}
	g_items.forEachItemType([&](ItemType& item) {
		if (!item.id || item.isMetaItem()) {
			return;
		}
		const auto classification = classifyAsset(item);
		if (!item.raw_brush) {
			item.raw_brush = newd RAWBrush(item.id);
			g_brushes.addBrush(item.raw_brush);
		}
		item.raw_brush->flagAsVisible();
		item.has_raw = true;
		// Same contract as addToTileset(): an item placed in a palette keeps its
		// place in "Others", so generating groups never empties that tileset.
		item.in_other_tileset = true;
		categories[Raw]->brushlist.push_back(item.raw_brush);
		++smartPaletteCounts[Raw];
		if (classification.category != Raw) {
			categories[classification.category]->brushlist.push_back(item.raw_brush);
			++smartPaletteCounts[classification.category];
		}
	});
	invalidateOtherTileset();
}

const MaterialsExtensionList& Materials::getExtensions() {
	return extensions;
}

bool Materials::loadMaterials(const FileName& identifier, wxString& error, wxArrayString& warnings, bool serverIdsToClientIds) {
	invalidateOtherTileset();
	std::set<wxString> visited;
	return loadMaterialsInternal(identifier, error, warnings, serverIdsToClientIds, visited);
}

bool Materials::loadMaterialsInternal(const FileName& identifier, wxString& error, wxArrayString& warnings, bool serverIdsToClientIds, std::set<wxString>& visited) {
	FileName normalizedIdentifier(identifier);
	normalizedIdentifier.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE);
	const wxString normalizedPath = normalizedIdentifier.GetFullPath();
	// Key on the resolved file: a symlink or junction alias of an included file
	// is the same file and must not restart the include chain.
	std::error_code canonicalError;
	const auto canonicalPath = std::filesystem::canonical(PathEncoding::FromUtf8(normalizedPath.ToStdString(wxConvUTF8)), canonicalError);
	const wxString visitKey = canonicalError ? normalizedPath : wxString::FromUTF8(PathEncoding::ToUtf8(canonicalPath));
	if (visited.count(visitKey) != 0) {
		warnings.push_back("Skipped repeated or cyclic materials include: " + normalizedPath);
		return true;
	}
	constexpr size_t MaximumIncludeDepth = 64;
	static thread_local size_t includeDepth = 0;
	if (includeDepth >= MaximumIncludeDepth) {
		error = wxString::Format("Materials includes are nested deeper than %zu files.", MaximumIncludeDepth);
		return false;
	}
	struct DepthGuard {
		size_t& depth;
		explicit DepthGuard(size_t& value) :
			depth(++value) { }
		~DepthGuard() {
			--depth;
		}
	} depthGuard(includeDepth);
	visited.insert(visitKey);

	if (ClientAssets::isLoaded()) {
		wxLogMessage("Canary/Crystal materials: loading " + normalizedPath);
	}
	pugi::xml_document doc;
	pugi::xml_parse_result result = doc.load_file(normalizedPath.mb_str());
	if (!result) {
		warnings.push_back("Could not open " + normalizedIdentifier.GetFullName() + " (file not found or syntax error)");
		return false;
	}

	pugi::xml_node node = doc.child("materials");
	if (!node) {
		warnings.push_back(normalizedIdentifier.GetFullName() + ": Invalid rootheader.");
		return false;
	}

	if (serverIdsToClientIds) {
		MaterialIdTranslationStats translation;
		TranslateMaterialNode(node, translation);
		if (translation.missing > 0) {
			warnings.push_back(wxString::Format("%s: %llu material item reference(s) have no Server ID to ClientID mapping and were left unchanged.", normalizedIdentifier.GetFullName(), static_cast<unsigned long long>(translation.missing)));
		}
	}
	unserializeMaterials(normalizedIdentifier, node, error, warnings, serverIdsToClientIds, visited);
	return true;
}

bool Materials::loadExtensions(const FileName& directoryName, wxString& error, wxArrayString& warnings) {
	invalidateOtherTileset();
	directoryName.Mkdir(0755, wxPATH_MKDIR_FULL); // Create if it doesn't exist

	wxDir ext_dir(directoryName.GetPath());
	if (!ext_dir.IsOpened()) {
		error = "Could not open extensions directory.";
		return false;
	}

	wxString filename;
	if (!ext_dir.GetFirst(&filename)) {
		// No extensions found
		return true;
	}

	StringVector clientVersions;
	do {
		FileName fn;
		fn.SetPath(directoryName.GetPath());
		fn.SetFullName(filename);
		if (fn.GetExt() != "xml") {
			continue;
		}

		pugi::xml_document doc;
		pugi::xml_parse_result result = doc.load_file(fn.GetFullPath().mb_str());
		if (!result) {
			warnings.push_back("Could not open " + filename + " (file not found or syntax error)");
			continue;
		}

		pugi::xml_node extensionNode = doc.child("materialsextension");
		if (!extensionNode) {
			warnings.push_back(filename + ": Invalid rootheader.");
			continue;
		}

		pugi::xml_attribute attribute;
		if (!(attribute = extensionNode.attribute("name"))) {
			warnings.push_back(filename + ": Couldn't read extension name.");
			continue;
		}

		const std::string& extensionName = attribute.as_string();
		if (!(attribute = extensionNode.attribute("author"))) {
			warnings.push_back(filename + ": Couldn't read extension name.");
			continue;
		}

		const std::string& extensionAuthor = attribute.as_string();
		if (!(attribute = extensionNode.attribute("description"))) {
			warnings.push_back(filename + ": Couldn't read extension name.");
			continue;
		}

		const std::string& extensionDescription = attribute.as_string();
		if (extensionName.empty() || extensionAuthor.empty() || extensionDescription.empty()) {
			warnings.push_back(filename + ": Couldn't read extension attributes (name, author, description).");
			continue;
		}

		std::string extensionUrl = extensionNode.attribute("url").as_string();
		extensionUrl.erase(std::remove(extensionUrl.begin(), extensionUrl.end(), '\''), extensionUrl.end());

		std::string extensionAuthorLink = extensionNode.attribute("authorurl").as_string();
		extensionAuthorLink.erase(std::remove(extensionAuthorLink.begin(), extensionAuthorLink.end(), '\''), extensionAuthorLink.end());

		auto* materialExtension = newd MaterialsExtension(extensionName, extensionAuthor, extensionDescription);
		materialExtension->url = extensionUrl;
		materialExtension->author_url = extensionAuthorLink;

		if ((attribute = extensionNode.attribute("client"))) {
			clientVersions.clear();
			const std::string& extensionClientString = attribute.as_string();

			size_t lastPosition = 0;
			size_t position = extensionClientString.find(';');
			while (position != std::string::npos) {
				clientVersions.push_back(extensionClientString.substr(lastPosition, position - lastPosition));
				lastPosition = position + 1;
				position = extensionClientString.find(';', lastPosition);
			}

			clientVersions.push_back(extensionClientString.substr(lastPosition));
			for (const std::string& version : clientVersions) {
				materialExtension->addVersion(version);
			}

			std::sort(materialExtension->version_list.begin(), materialExtension->version_list.end(), VersionComparisonPredicate);

			auto duplicate = std::unique(materialExtension->version_list.begin(), materialExtension->version_list.end());
			while (duplicate != materialExtension->version_list.end()) {
				materialExtension->version_list.erase(duplicate);
				duplicate = std::unique(materialExtension->version_list.begin(), materialExtension->version_list.end());
			}
		} else {
			warnings.push_back(filename + ": Extension is not available for any version.");
		}

		extensions.push_back(materialExtension);
		if (materialExtension->isForVersion(g_gui.GetCurrentVersionID())) {
			if (ClientAssets::isLoaded()) {
				MaterialIdTranslationStats translation;
				TranslateMaterialNode(extensionNode, translation);
			}
			std::set<wxString> visited;
			unserializeMaterials(fn, extensionNode, error, warnings, false, visited);
		}
	} while (ext_dir.GetNext(&filename));

	return true;
}

bool Materials::unserializeMaterials(const FileName& filename, pugi::xml_node node, wxString& error, wxArrayString& warnings, bool serverIdsToClientIds, std::set<wxString>& visited) {
	wxString warning;
	pugi::xml_attribute attribute;
	for (pugi::xml_node childNode = node.first_child(); childNode; childNode = childNode.next_sibling()) {
		const std::string& childName = as_lower_str(childNode.name());
		if (childName == "include") {
			if (!(attribute = childNode.attribute("file"))) {
				continue;
			}

			const wxString includeFile(attribute.as_string(), wxConvUTF8);
			if (includeFile.empty()) {
				warnings.push_back(filename.GetFullName() + ": Ignored an empty materials include.");
				continue;
			}
			// wxFileName(path, name) treats separators inside `name` as part of a
			// filename on Windows. Resolve nested includes as complete relative
			// paths so entries such as "brushs/animals.xml" keep their directory.
			FileName includeName(includeFile);
			if (!includeName.IsAbsolute()) {
				includeName.MakeAbsolute(filename.GetPath());
			}

			wxString subError;
			if (!loadMaterialsInternal(includeName, subError, warnings, serverIdsToClientIds, visited)) {
				warnings.push_back("Error while loading file \"" + includeName.GetFullName() + "\": " + subError);
			}
		} else if (childName == "metaitem") {
			g_items.loadMetaItem(childNode);
		} else if (childName == "border") {
			g_brushes.unserializeBorder(childNode, warnings);
			if (warning.size()) {
				warnings.push_back("materials.xml: " + warning);
			}
		} else if (childName == "brush") {
			g_brushes.unserializeBrush(childNode, warnings);
			if (warning.size()) {
				warnings.push_back("materials.xml: " + warning);
			}
		} else if (childName == "tileset") {
			unserializeTileset(childNode, warnings);
		}
	}
	return true;
}

void Materials::createOtherTileset(const std::function<void(size_t, size_t)>& progress) {
	// Skip the expensive full item-DB + creature rescan when nothing changed since the
	// last build. This runs on every palette refresh (CreaturePalettePanel::OnUpdate),
	// so rebuilding unconditionally re-scans every item id and every creature each time.
	const size_t cur_creature_count = g_creatures.size();
	const uint64_t itemRevision = g_items.getRevision();
	const uint64_t creatureRevision = g_creatures.getRevision();
	const size_t cur_item_count = g_items.getLoadedItemCount();
	const size_t total = cur_item_count + cur_creature_count;
	auto lastPump = std::chrono::steady_clock::now();
	auto report = [&](size_t completed, bool force = false) {
		const auto now = std::chrono::steady_clock::now();
		if (progress && (force || now - lastPump >= std::chrono::milliseconds(100))) {
			lastPump = now;
			progress(completed, total);
		}
	};
	report(0, true);
	if (other_tileset_valid && tilesets.count("Others") && tilesets.count("NPCs")
		&& cur_creature_count == other_tileset_creature_count
		&& itemRevision == other_tileset_item_revision
		&& creatureRevision == other_tileset_creature_revision) {
		report(total, true);
		return;
	}

	Tileset* others;
	Tileset* npc_tileset;

	if (tilesets["Others"] != nullptr) {
		others = tilesets["Others"];
		others->clear();
	} else {
		others = newd Tileset(g_brushes, "Others");
		tilesets["Others"] = others;
	}

	if (tilesets["NPCs"] != nullptr) {
		npc_tileset = tilesets["NPCs"];
		npc_tileset->clear();
	} else {
		npc_tileset = newd Tileset(g_brushes, "NPCs");
		tilesets["NPCs"] = npc_tileset;
	}

	size_t completed = 0;
	g_items.forEachItemType([&](ItemType& it) {
		report(completed++);
		if (it.id == 0) {
			return;
		}

		if (!it.isMetaItem()) {
			Brush* brush;
			if (it.in_other_tileset) {
				others->getCategory(TILESET_RAW)->brushlist.push_back(it.raw_brush);
				return;
			} else if (it.raw_brush == nullptr) {
				brush = it.raw_brush = newd RAWBrush(it.id);
				it.has_raw = true;
				g_brushes.addBrush(it.raw_brush);
			} else if (!it.has_raw) {
				brush = it.raw_brush;
			} else {
				return;
			}

			brush->flagAsVisible();
			others->getCategory(TILESET_RAW)->brushlist.push_back(it.raw_brush);
			it.in_other_tileset = true;
		}
	});

	for (auto iter = g_creatures.begin(); iter != g_creatures.end(); ++iter) {
		report(completed++);
		CreatureType* type = iter->second;
		if (type->in_other_tileset) {
			if (type->isNpc) {
				npc_tileset->getCategory(TILESET_CREATURE)->brushlist.push_back(type->brush);
			} else {
				others->getCategory(TILESET_CREATURE)->brushlist.push_back(type->brush);
			}
		} else if (type->brush == nullptr) {
			type->brush = newd CreatureBrush(type);
			g_brushes.addBrush(type->brush);
			type->brush->flagAsVisible();
			type->in_other_tileset = true;
			if (type->isNpc) {
				npc_tileset->getCategory(TILESET_CREATURE)->brushlist.push_back(type->brush);
			} else {
				others->getCategory(TILESET_CREATURE)->brushlist.push_back(type->brush);
			}
		}
	}

	other_tileset_creature_count = cur_creature_count;
	other_tileset_item_revision = itemRevision;
	other_tileset_creature_revision = creatureRevision;
	other_tileset_valid = true;
	bumpPaletteRevision();
	report(total, true);
}

bool Materials::unserializeTileset(pugi::xml_node node, wxArrayString& warnings) {
	pugi::xml_attribute attribute;
	if (!(attribute = node.attribute("name"))) {
		warnings.push_back("Couldn't read tileset name");
		return false;
	}

	const std::string& name = attribute.as_string();

	Tileset* tileset;
	auto it = tilesets.find(name);
	if (it != tilesets.end()) {
		tileset = it->second;
	} else {
		tileset = newd Tileset(g_brushes, name);
		tilesets.insert(std::make_pair(name, tileset));
	}

	for (pugi::xml_node childNode = node.first_child(); childNode; childNode = childNode.next_sibling()) {
		tileset->loadCategory(childNode, warnings);
	}
	return true;
}

bool Materials::hasCollections(const TilesetContainer& tilesets) {
	for (const auto& [name, entry] : tilesets) {
		const Tileset* tileset = entry;
		const auto* category = tileset ? tileset->getCategory(TILESET_COLLECTION) : nullptr;
		if (category && category->size() > 0) {
			return true;
		}
	}
	return false;
}

void Materials::addToTileset(const std::string& tilesetName, uint32_t itemId, TilesetCategoryType categoryType) {
	ItemType& it = g_items[itemId];

	if (it.id == 0) {
		return;
	}

	Tileset* tileset;
	auto _it = tilesets.find(tilesetName);
	if (_it != tilesets.end()) {
		tileset = _it->second;
	} else {
		tileset = newd Tileset(g_brushes, tilesetName);
		tilesets.insert(std::make_pair(tilesetName, tileset));
	}

	TilesetCategory* category = tileset->getCategory(categoryType);

	if (!it.isMetaItem()) {
		Brush* brush;
		if (it.raw_brush == nullptr) {
			brush = it.raw_brush = newd RAWBrush(it.id);
			it.has_raw = true;
			g_brushes.addBrush(it.raw_brush);
		} else {
			brush = it.raw_brush;
		}

		brush->flagAsVisible();
		if (categoryType == TILESET_COLLECTION) {
			brush->setCollection();
			it.collection_brush = brush;
		}
		if (!category->containsBrush(brush)) {
			category->brushlist.push_back(brush);
			invalidateOtherTileset();
		}
		it.in_other_tileset = true;
	}
}

bool Materials::isInTileset(Item* item, const std::string& tilesetName) const {
	const ItemType& it = g_items[item->getID()];

	return it.id != 0 && (isInTileset(it.brush, tilesetName) || isInTileset(it.doodad_brush, tilesetName) || isInTileset(it.raw_brush, tilesetName) || isInTileset(it.collection_brush, tilesetName));
}

bool Materials::isInTileset(Brush* brush, const std::string& tilesetName) const {
	if (!brush) {
		return false;
	}

	auto tilesetiter = tilesets.find(tilesetName);
	if (tilesetiter == tilesets.end()) {
		return false;
	}
	Tileset* tileset = tilesetiter->second;

	return tileset->containsBrush(brush);
}
