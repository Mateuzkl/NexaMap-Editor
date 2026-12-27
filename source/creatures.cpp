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

#include "gui.h"
#include "materials.h"
#include "brush.h"
#include "creatures.h"
#include "creature_brush.h"
#include "lua_parser.h"

#include <wx/dir.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <map>
#include <system_error>
#include <thread>

CreatureDatabase g_creatures;

namespace {
	enum class LuaCreatureKind {
		Monster,
		Npc,
	};

	std::string parseLuaCreatureName(std::string_view content, LuaCreatureKind kind) {
		if (kind == LuaCreatureKind::Npc) {
			std::string name = LuaParser::parseCreateCall(content, "Game.createNpcType");
			if (name.empty()) {
				name = LuaParser::parseLocalString(content, "internalNpcName");
			}
			return name;
		}

		std::string name = LuaParser::parseCreateCall(content, "Game.createMonsterType");
		if (name.empty()) {
			name = LuaParser::parseLocalString(content, "internalMonsterName");
		}
		return name;
	}

	std::unique_ptr<CreatureType> parseLuaCreature(std::string_view content, LuaCreatureKind kind) {
		const std::string name = parseLuaCreatureName(content, kind);
		if (name.empty()) {
			return nullptr;
		}

		auto creatureType = std::make_unique<CreatureType>();
		creatureType->name = name;
		creatureType->isNpc = kind == LuaCreatureKind::Npc;
		creatureType->standard = false;

		if (!LuaParser::parseOutfit(content, creatureType->outfit)) {
			return nullptr;
		}
		return creatureType;
	}

	void addOrUpdateLuaCreature(CreatureMap& creatureMap, CreatureType* creatureType, bool standard) {
		auto iter = creatureMap.find(as_lower_str(creatureType->name));
		if (iter == creatureMap.end()) {
			creatureType->standard = standard;
			creatureMap[as_lower_str(creatureType->name)] = creatureType;
			return;
		}

		CreatureType* current = iter->second;
		CreatureBrush* currentBrush = current->brush;
		const bool inOtherTileset = current->in_other_tileset;
		*current = *creatureType;
		current->brush = currentBrush;
		current->in_other_tileset = inOtherTileset;
		current->standard = standard;
		current->missing = false;
		delete creatureType;
	}
}

CreatureType::CreatureType() :
	isNpc(false),
	missing(false),
	in_other_tileset(false),
	standard(false),
	name(""),
	brush(nullptr) {
	////
}

CreatureType::CreatureType(const CreatureType& ct) :
	isNpc(ct.isNpc),
	missing(ct.missing),
	in_other_tileset(ct.in_other_tileset),
	standard(ct.standard),
	name(ct.name),
	outfit(ct.outfit),
	brush(ct.brush) {
	////
}

// NOLINTNEXTLINE(bugprone-unhandled-self-assignment) - members are value/non-owning pointers; self-assign is safe.
CreatureType& CreatureType::operator=(const CreatureType& ct) {
	isNpc = ct.isNpc;
	missing = ct.missing;
	in_other_tileset = ct.in_other_tileset;
	standard = ct.standard;
	name = ct.name;
	outfit = ct.outfit;
	brush = ct.brush;
	return *this;
}

CreatureType::~CreatureType() {
	////
}

CreatureType* CreatureType::loadFromXML(pugi::xml_node node, wxArrayString& warnings) {
	pugi::xml_attribute attribute;
	std::string tmpType;
	if ((attribute = node.attribute("type"))) {
		tmpType = attribute.as_string();
	} else {
		const std::string nodeName = as_lower_str(node.name());
		if (nodeName == "monster" || nodeName == "npc") {
			tmpType = nodeName;
		}
	}
	if (tmpType.empty()) {
		warnings.push_back("Couldn't read type tag of creature node.");
		return nullptr;
	}

	if (tmpType != "monster" && tmpType != "npc") {
		warnings.push_back("Invalid type tag of creature node \"" + wxstr(tmpType) + "\"");
		return nullptr;
	}

	if (!(attribute = node.attribute("name"))) {
		warnings.push_back("Couldn't read name tag of creature node.");
		return nullptr;
	}

	auto* ct = newd CreatureType();
	ct->name = attribute.as_string();
	ct->isNpc = tmpType == "npc";

	if ((attribute = node.attribute("looktype"))) {
		ct->outfit.lookType = attribute.as_int();
		if (g_gui.gfx.getCreatureSprite(ct->outfit.lookType) == nullptr) {
			warnings.push_back("Invalid creature \"" + wxstr(ct->name) + "\" look type #" + std::to_string(ct->outfit.lookType));
		}
	}

	if ((attribute = node.attribute("lookitem"))) {
		ct->outfit.lookItem = attribute.as_int();
	}

	if ((attribute = node.attribute("lookmount"))) {
		ct->outfit.lookMount = attribute.as_int();
	}

	if ((attribute = node.attribute("lookaddon")) || (attribute = node.attribute("lookaddons"))) {
		ct->outfit.lookAddon = attribute.as_int();
	}

	if ((attribute = node.attribute("lookhead"))) {
		ct->outfit.lookHead = attribute.as_int();
	}

	if ((attribute = node.attribute("lookbody"))) {
		ct->outfit.lookBody = attribute.as_int();
	}

	if ((attribute = node.attribute("looklegs"))) {
		ct->outfit.lookLegs = attribute.as_int();
	}

	if ((attribute = node.attribute("lookfeet"))) {
		ct->outfit.lookFeet = attribute.as_int();
	}

	if ((attribute = node.attribute("lookmounthead"))) {
		ct->outfit.lookMountHead = attribute.as_int();
	}

	if ((attribute = node.attribute("lookmountbody"))) {
		ct->outfit.lookMountBody = attribute.as_int();
	}

	if ((attribute = node.attribute("lookmountlegs"))) {
		ct->outfit.lookMountLegs = attribute.as_int();
	}

	if ((attribute = node.attribute("lookmountfeet"))) {
		ct->outfit.lookMountFeet = attribute.as_int();
	}

	return ct;
}

CreatureType* CreatureType::loadFromOTXML(const FileName& filename, pugi::xml_document& doc, wxArrayString& warnings) {
	ASSERT(doc != nullptr);

	bool isNpc;
	pugi::xml_node node;
	if ((node = doc.child("monster"))) {
		isNpc = false;
	} else if ((node = doc.child("npc"))) {
		isNpc = true;
	} else {
		warnings.push_back("This file is not a monster/npc file");
		return nullptr;
	}

	pugi::xml_attribute attribute;
	if (!(attribute = node.attribute("name"))) {
		warnings.push_back("Couldn't read name tag of creature node.");
		return nullptr;
	}

	auto* ct = newd CreatureType();
	if (isNpc) {
		ct->name = nstr(filename.GetName());
	} else {
		ct->name = attribute.as_string();
	}
	ct->isNpc = isNpc;

	for (pugi::xml_node optionNode = node.first_child(); optionNode; optionNode = optionNode.next_sibling()) {
		if (as_lower_str(optionNode.name()) != "look") {
			continue;
		}

		if ((attribute = optionNode.attribute("type"))) {
			ct->outfit.lookType = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("item")) || (attribute = optionNode.attribute("lookex")) || (attribute = optionNode.attribute("typeex"))) {
			ct->outfit.lookItem = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("mount"))) {
			ct->outfit.lookMount = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("addon"))) {
			ct->outfit.lookAddon = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("head"))) {
			ct->outfit.lookHead = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("body"))) {
			ct->outfit.lookBody = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("legs"))) {
			ct->outfit.lookLegs = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("feet"))) {
			ct->outfit.lookFeet = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("mounthead"))) {
			ct->outfit.lookMountHead = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("mountbody"))) {
			ct->outfit.lookMountBody = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("mountlegs"))) {
			ct->outfit.lookMountLegs = attribute.as_int();
		}

		if ((attribute = optionNode.attribute("mountfeet"))) {
			ct->outfit.lookMountFeet = attribute.as_int();
		}
	}
	return ct;
}

CreatureDatabase::CreatureDatabase() {
	////
}

CreatureDatabase::~CreatureDatabase() {
	clear();
}

void CreatureDatabase::clear() {
	++revision;
	for (auto iter = creature_map.begin(); iter != creature_map.end(); ++iter) {
		delete iter->second;
	}
	creature_map.clear();
}

void CreatureDatabase::swap(CreatureDatabase& other) noexcept {
	creature_map.swap(other.creature_map);
	std::swap(revision, other.revision);
}

CreatureType* CreatureDatabase::operator[](const std::string& name) {
	auto iter = creature_map.find(as_lower_str(name));
	if (iter != creature_map.end()) {
		return iter->second;
	}
	return nullptr;
}

CreatureType* CreatureDatabase::addMissingCreatureType(const std::string& name, bool isNpc) {
	assert((*this)[name] == nullptr);

	auto* ct = newd CreatureType();
	ct->name = name;
	ct->isNpc = isNpc;
	ct->missing = true;
	ct->outfit.lookType = 130;

	creature_map.insert(std::make_pair(as_lower_str(name), ct));
	++revision;
	return ct;
}

CreatureType* CreatureDatabase::addCreatureType(const std::string& name, bool isNpc, const Outfit& outfit) {
	assert((*this)[name] == nullptr);

	auto* ct = newd CreatureType();
	ct->name = name;
	ct->isNpc = isNpc;
	ct->missing = false;
	ct->outfit = outfit;

	creature_map.insert(std::make_pair(as_lower_str(name), ct));
	++revision;
	return ct;
}

void CreatureDatabase::applyWorkspaceCreature(std::unique_ptr<CreatureType> creatureType, bool standard) {
	if (!creatureType) {
		return;
	}
	addOrUpdateLuaCreature(creature_map, creatureType.release(), standard);
	++revision;
}

bool CreatureDatabase::hasMissing() const {
	for (auto iter = creature_map.begin(); iter != creature_map.end(); ++iter) {
		if (iter->second->missing) {
			return true;
		}
	}
	return false;
}

bool CreatureDatabase::loadFromXML(const FileName& filename, bool standard, wxString& error, wxArrayString& warnings, const ImportProgress& progress) {
	const auto started = std::chrono::steady_clock::now();
	const wxString label = (standard ? "Loading " : "Loading user ") + filename.GetFullName();
	if (progress) {
		progress(label + "...");
	}
	pugi::xml_document doc;
	pugi::xml_parse_result result = doc.load_file(filename.GetFullPath().mb_str());
	if (!result) {
		error = "Couldn't open file \"" + filename.GetFullName() + "\", invalid format?";
		return false;
	}

	pugi::xml_node node = doc.child("creatures");
	std::string childName = "creature";
	if (!node) {
		node = doc.child("monsters");
		childName = "monster";
	}
	if (!node) {
		node = doc.child("npcs");
		childName = "npc";
	}
	if (!node) {
		error = "Invalid file signature, this file is not a valid creatures file.";
		return false;
	}

	const size_t total = static_cast<size_t>(std::distance(node.begin(), node.end()));
	size_t processed = 0;
	size_t sharedCatalogNames = 0;
	size_t identicalEntries = 0;
	auto lastPump = started;
	for (pugi::xml_node creatureNode = node.first_child(); creatureNode; creatureNode = creatureNode.next_sibling()) {
		++processed;
		const auto now = std::chrono::steady_clock::now();
		if (progress && now - lastPump >= std::chrono::milliseconds(100)) {
			progress(wxString::Format("%s: %zu / %zu entries", label, processed - 1, total));
			lastPump = now;
		}
		if (as_lower_str(creatureNode.name()) != childName) {
			continue;
		}

		std::unique_ptr<CreatureType> creatureType(CreatureType::loadFromXML(creatureNode, warnings));
		if (creatureType) {
			creatureType->standard = standard;
			if (const CreatureType* current = (*this)[creatureType->name]) {
				if (!current->missing && current->isNpc == creatureType->isNpc && current->outfit == creatureType->outfit) {
					++identicalEntries;
				} else if (standard && current->standard && current->isNpc != creatureType->isNpc) {
					// The bundled monster and NPC catalogs legitimately share names.
					// The current name-based database keeps its first fallback; the
					// active server Lua import still updates it afterwards in place.
					++sharedCatalogNames;
				} else {
					warnings.push_back("Duplicate creature type name \"" + wxstr(creatureType->name) + "\" in " + filename.GetFullName() + ": conflicting definition; keeping the existing " + (current->isNpc ? "NPC" : "monster") + " definition.");
				}
			} else {
				const std::string key = as_lower_str(creatureType->name);
				creature_map.emplace(key, creatureType.get());
				++revision;
				creatureType.release();
			}
		}
	}
	if (sharedCatalogNames || identicalEntries) {
		wxLogMessage("Creature catalog %s: %zu identical entries merged; %zu shared monster/NPC names kept with the first catalog definition. Active server imports take precedence.", filename.GetFullName(), identicalEntries, sharedCatalogNames);
	}
	if (progress) {
		progress(wxString::Format("%s: %zu / %zu entries", label, processed, total));
		std::clog << "[loading] " << label.ToStdString() << ": " << processed << " XML entries in "
				  << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count() << " ms\n";
	}
	return true;
}

bool CreatureDatabase::importXMLFromOT(const FileName& filename, wxString& error, wxArrayString& warnings) {
	pugi::xml_document doc;
	pugi::xml_parse_result result = doc.load_file(filename.GetFullPath().mb_str());
	if (!result) {
		error = "Couldn't open file \"" + filename.GetFullName() + "\", invalid format?";
		return false;
	}

	pugi::xml_node node;
	if ((node = doc.child("monsters"))) {
		for (pugi::xml_node monsterNode = node.first_child(); monsterNode; monsterNode = monsterNode.next_sibling()) {
			if (as_lower_str(monsterNode.name()) != "monster") {
				continue;
			}

			pugi::xml_attribute attribute;
			if (!(attribute = monsterNode.attribute("file"))) {
				continue;
			}

			FileName monsterFile(filename);
			monsterFile.SetFullName(wxString(attribute.as_string(), wxConvUTF8));

			pugi::xml_document monsterDoc;
			pugi::xml_parse_result monsterResult = monsterDoc.load_file(monsterFile.GetFullPath().mb_str());
			if (!monsterResult) {
				continue;
			}

			CreatureType* creatureType = CreatureType::loadFromOTXML(monsterFile, monsterDoc, warnings);
			if (creatureType) {
				CreatureType* current = (*this)[creatureType->name];
				if (current) {
					CreatureBrush* currentBrush = current->brush;
					const bool inOtherTileset = current->in_other_tileset;
					*current = *creatureType;
					current->brush = currentBrush;
					current->in_other_tileset = inOtherTileset;
					++revision;
					delete creatureType;
				} else {
					creature_map[as_lower_str(creatureType->name)] = creatureType;
					++revision;

					Tileset* tileSet = nullptr;
					if (creatureType->isNpc) {
						tileSet = g_materials.tilesets["NPCs"];
					} else {
						tileSet = g_materials.tilesets["Others"];
					}
					ASSERT(tileSet != nullptr);

					Brush* brush = newd CreatureBrush(creatureType);
					g_brushes.addBrush(brush);

					TilesetCategory* tileSetCategory = tileSet->getCategory(TILESET_CREATURE);
					tileSetCategory->brushlist.push_back(brush);
				}
			}
		}
	} else if ((node = doc.child("monster")) || (node = doc.child("npc"))) {
		CreatureType* creatureType = CreatureType::loadFromOTXML(filename, doc, warnings);
		if (creatureType) {
			CreatureType* current = (*this)[creatureType->name];

			if (current) {
				CreatureBrush* currentBrush = current->brush;
				const bool inOtherTileset = current->in_other_tileset;
				*current = *creatureType;
				current->brush = currentBrush;
				current->in_other_tileset = inOtherTileset;
				++revision;
				delete creatureType;
			} else {
				creature_map[as_lower_str(creatureType->name)] = creatureType;
				++revision;

				Tileset* tileSet = nullptr;
				if (creatureType->isNpc) {
					tileSet = g_materials.tilesets["NPCs"];
				} else {
					tileSet = g_materials.tilesets["Others"];
				}
				ASSERT(tileSet != nullptr);

				Brush* brush = newd CreatureBrush(creatureType);
				g_brushes.addBrush(brush);

				TilesetCategory* tileSetCategory = tileSet->getCategory(TILESET_CREATURE);
				tileSetCategory->brushlist.push_back(brush);
			}
		}
	} else {
		error = "This is not valid OT npc/monster data file.";
		return false;
	}
	return true;
}

bool CreatureDatabase::importLuaFromOT(const FileName& filename, wxString& error, wxArrayString& warnings) {
	const auto content = LuaParser::readFileContent(nstr(filename.GetFullPath()));
	if (content.empty()) {
		warnings.push_back("Could not open: " + filename.GetFullPath());
	}
	auto creatureType = parseLuaCreature(content, LuaCreatureKind::Monster);
	if (!creatureType) {
		creatureType = parseLuaCreature(content, LuaCreatureKind::Npc);
	}
	if (!creatureType) {
		error = "This is not valid Lua monster/npc data file.";
		return false;
	}

	addOrUpdateLuaCreature(creature_map, creatureType.release(), false);
	++revision;
	g_materials.createOtherTileset();
	return true;
}

static bool importLuaDirectory(
	CreatureMap& creatureMap,
	const wxString& directory,
	LuaCreatureKind kind,
	wxString& error,
	wxArrayString& warnings,
	const wxString& label,
	const CreatureDatabase::ImportProgress& progress,
	bool updatePalettes,
	CreatureDatabase::ImportedCreatureList* importedList = nullptr
) {
	if (directory.IsEmpty()) {
		return true;
	}
	if (!wxDir::Exists(directory)) {
		error = label + " Lua directory does not exist: " + directory;
		return false;
	}

	const auto started = std::chrono::steady_clock::now();
	auto lastPump = started;
	auto report = [&](const wxString& message, bool force = false) {
		const auto now = std::chrono::steady_clock::now();
		if (!force && now - lastPump < std::chrono::milliseconds(100)) {
			return;
		}
		lastPump = now;
		if (progress) {
			progress(message);
		} else {
			wxSafeYield();
		}
	};

	// GetAllFiles() offers no callbacks and could leave the dialog frozen
	// while traversing a large server tree. The total is unknown until traversal ends.
	wxArrayString luaFiles;
	class Traverser final : public wxDirTraverser {
	public:
		Traverser(wxArrayString& files, std::function<void()> pulse) :
			files(files), pulse(std::move(pulse)) { }
		wxDirTraverseResult OnFile(const wxString& path) override {
			files.push_back(path);
			pulse();
			return wxDIR_CONTINUE;
		}
		wxDirTraverseResult OnDir(const wxString&) override {
			pulse();
			return wxDIR_CONTINUE;
		}

	private:
		wxArrayString& files;
		std::function<void()> pulse;
	};
	const wxString scanning = "Finding server " + label + " Lua files...";
	report(scanning, true);
	Traverser traverser(luaFiles, [&] { report(scanning + wxString::Format(" (%zu found)", luaFiles.size())); });
	wxDir dir(directory);
	dir.Traverse(traverser, "*.lua", wxDIR_FILES | wxDIR_DIRS | wxDIR_HIDDEN | wxDIR_NO_FOLLOW);
	// Convert and sort paths once on the UI thread. Workers read plain strings
	// and parse private records. Publish in source order so duplicate names
	// have exactly the same winner and warnings regardless of disk latency.
	struct LuaSource {
		wxString key;
		wxString path;
		std::string filename;
		std::unique_ptr<CreatureType> creature;
		bool unreadable = false;
	};
	std::vector<LuaSource> sources;
	sources.reserve(luaFiles.size());
	for (const auto& path : luaFiles) {
		sources.push_back({ wxFileName(path).GetFullPath(wxPATH_UNIX).Lower(), path, nstr(path), nullptr });
	}
	std::sort(sources.begin(), sources.end(), [](const LuaSource& a, const LuaSource& b) {
		return a.key == b.key ? a.path < b.path : a.key < b.key;
	});

	std::atomic_size_t completed { 0 };
	const auto readSource = [&](LuaSource& source) {
		const auto content = LuaParser::readFileContent(source.filename);
		source.unreadable = content.empty();
		source.creature = parseLuaCreature(content, kind);
		completed.fetch_add(1, std::memory_order_relaxed);
	};
	auto importStatus = [&] { return wxString::Format("Importing server %s: %zu / %zu Lua files", label, completed.load(), sources.size()); };
	report(importStatus(), true);
	if (sources.size() < 32) {
		for (auto& source : sources) {
			readSource(source);
			report(importStatus());
		}
	} else {
		std::atomic_size_t next { 0 };
		const auto readSources = [&] {
			for (;;) {
				const size_t index = next.fetch_add(1, std::memory_order_relaxed);
				if (index >= sources.size()) {
					return;
				}
				readSource(sources[index]);
			}
		};
		const unsigned workerCount = std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
		std::vector<std::future<void>> workers;
		for (unsigned i = 0; i < workerCount; ++i) {
			try {
				workers.emplace_back(std::async(std::launch::async, readSources));
			} catch (const std::system_error& exception) {
				if (workers.empty()) {
					error = "Could not start a Lua import worker: " + wxString::FromUTF8(exception.what());
					return false;
				}
				// The existing workers can finish the shared queue.
				break;
			}
		}
		for (auto& worker : workers) {
			while (worker.wait_for(std::chrono::milliseconds(75)) == std::future_status::timeout) {
				report(importStatus());
			}
			worker.get();
		}
	}
	std::map<std::string, wxString> importedSources;
	std::map<std::string, size_t> importedRecordIndexes;
	for (auto& source : sources) {
		const auto& filePath = source.path;
		if (source.unreadable) {
			warnings.push_back("Could not open: " + filePath);
		}
		CreatureType* creatureType = source.creature.get();
		// Creatures discovered automatically from the active server workspace
		// belong to that workspace. Do not persist them into the shared user
		// creature overlay, where they would be reloaded as stale duplicates
		// when another TFS/Canary/Crystal project is opened.
		if (creatureType) {
			const std::string normalizedName = as_lower_str(creatureType->name);
			auto [sourceIt, inserted] = importedSources.emplace(normalizedName, filePath);
			if (!inserted) {
				warnings.push_back(
					"Duplicate server creature '" + wxString::FromUTF8(creatureType->name)
					+ "': " + sourceIt->second + " is overridden by " + filePath
				);
				sourceIt->second = filePath;
			}
			if (importedList) {
				CreatureDatabase::ImportedCreatureRecord record {
					normalizedName,
					creatureType->name,
					creatureType->isNpc,
					creatureType->outfit,
				};
				auto [recordIt, recordInserted] = importedRecordIndexes.emplace(normalizedName, importedList->size());
				if (recordInserted) {
					importedList->push_back(std::move(record));
				} else {
					(*importedList)[recordIt->second] = std::move(record);
				}
			}
			addOrUpdateLuaCreature(creatureMap, source.creature.release(), true);
		}
	}
	report(importStatus(), true);
	std::clog << "[loading] " << label.ToStdString() << ": " << sources.size() << " Lua files enumerated/imported in "
			  << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count() << " ms\n";
	// Resource loading builds palettes once, after materials and both imports.
	if (updatePalettes) {
		report("Building creature palettes...", true);
		g_materials.createOtherTileset();
	}
	return true;
}

bool CreatureDatabase::importMonstersFromLuaDir(const wxString& directory, wxString& error, wxArrayString& warnings, const ImportProgress& progress, bool updatePalettes, ImportedCreatureList* importedList) {
	// Updates happen in place; bump first so the palette rebuild at the end of the
	// import sees a new revision even when the creature count is unchanged.
	++revision;
	return importLuaDirectory(creature_map, directory, LuaCreatureKind::Monster, error, warnings, "monsters", progress, updatePalettes, importedList);
}

bool CreatureDatabase::importNpcsFromLuaDir(const wxString& directory, wxString& error, wxArrayString& warnings, const ImportProgress& progress, bool updatePalettes, ImportedCreatureList* importedList) {
	// Updates happen in place; bump first so the palette rebuild at the end of the
	// import sees a new revision even when the creature count is unchanged.
	++revision;
	return importLuaDirectory(creature_map, directory, LuaCreatureKind::Npc, error, warnings, "NPCs", progress, updatePalettes, importedList);
}

bool CreatureDatabase::saveToXML(const FileName& filename) {
	pugi::xml_document doc;

	pugi::xml_node decl = doc.prepend_child(pugi::node_declaration);
	decl.append_attribute("version") = "1.0";

	pugi::xml_node creatureNodes = doc.append_child("creatures");
	for (const auto& creatureEntry : creature_map) {
		CreatureType* creatureType = creatureEntry.second;
		if (!creatureType->standard) {
			pugi::xml_node creatureNode = creatureNodes.append_child("creature");

			creatureNode.append_attribute("name") = creatureType->name.c_str();
			creatureNode.append_attribute("type") = creatureType->isNpc ? "npc" : "monster";

			const Outfit& outfit = creatureType->outfit;
			creatureNode.append_attribute("looktype") = outfit.lookType;
			creatureNode.append_attribute("lookitem") = outfit.lookItem;
			creatureNode.append_attribute("lookmount") = outfit.lookMount;
			creatureNode.append_attribute("lookaddon") = outfit.lookAddon;
			creatureNode.append_attribute("lookhead") = outfit.lookHead;
			creatureNode.append_attribute("lookbody") = outfit.lookBody;
			creatureNode.append_attribute("looklegs") = outfit.lookLegs;
			creatureNode.append_attribute("lookfeet") = outfit.lookFeet;
			creatureNode.append_attribute("lookmounthead") = outfit.lookMountHead;
			creatureNode.append_attribute("lookmountbody") = outfit.lookMountBody;
			creatureNode.append_attribute("lookmountlegs") = outfit.lookMountLegs;
			creatureNode.append_attribute("lookmountfeet") = outfit.lookMountFeet;
		}
	}
	return doc.save_file(filename.GetFullPath().mb_str(), "\t", pugi::format_default, pugi::encoding_utf8);
}
