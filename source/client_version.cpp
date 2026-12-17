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

#include "settings.h"
#include "filehandle.h"

#include "gui.h"

#include "client_version.h"
#include "otml.h"
#include "path_encoding.h"
#include <wx/dir.h>

#include <filesystem>
#include <utility>

// Static methods to load/save

ClientVersion::VersionMap ClientVersion::client_versions;
ClientVersionList ClientVersion::client_version_order;
ClientVersion* ClientVersion::latest_version = nullptr;
ClientVersion::OtbMap ClientVersion::otb_versions;

void ClientVersion::loadVersions() {
	// Clean up old stuff
	ClientVersion::unloadVersions();

	// Locate the clients.xml file
	wxFileName file_to_load;

	wxFileName exec_dir_client_xml;
	exec_dir_client_xml.Assign(g_gui.GetExecDirectory());
	exec_dir_client_xml.SetFullName("clients.xml");

	wxFileName data_dir_client_xml;
	data_dir_client_xml.Assign(g_gui.GetDataDirectory());
	data_dir_client_xml.SetFullName("clients.xml");

	wxFileName work_dir_client_xml;
	work_dir_client_xml.Assign(g_gui.getFoundDataDirectory());
	work_dir_client_xml.SetFullName("clients.xml");

	file_to_load = exec_dir_client_xml;
	if (!file_to_load.FileExists()) {
		file_to_load = data_dir_client_xml;
		if (!file_to_load.FileExists()) {
			file_to_load = work_dir_client_xml;
			if (!file_to_load.FileExists()) {
				file_to_load.Clear();
			}
		}
	}

	if (!file_to_load.FileExists()) {
		wxLogError(wxString() + "Could not load clients.xml, editor will NOT be able to load any client data files.\n" + "Checked paths:\n" + exec_dir_client_xml.GetFullPath() + "\n" + data_dir_client_xml.GetFullPath() + "\n" + work_dir_client_xml.GetFullPath());
		return;
	}

	// Parse the file
	pugi::xml_document doc;
	pugi::xml_parse_result result = doc.load_file(file_to_load.GetFullPath().mb_str());
	if (result) {
		pugi::xml_node node = doc.child("client_config");
		if (!node) {
			wxLogError("Could not load clients.xml (syntax error), editor will NOT be able to load any client data files.");
			return;
		}

		for (pugi::xml_node childNode = node.first_child(); childNode; childNode = childNode.next_sibling()) {
			const std::string& childName = as_lower_str(childNode.name());
			if (childName == "otbs") {
				for (pugi::xml_node otbNode = childNode.first_child(); otbNode; otbNode = otbNode.next_sibling()) {
					if (as_lower_str(otbNode.name()) == "otb") {
						loadOTBInfo(otbNode);
					}
				}
			} else if (childName == "clients") {
				for (pugi::xml_node versionNode = childNode.first_child(); versionNode; versionNode = versionNode.next_sibling()) {
					if (as_lower_str(versionNode.name()) == "client") {
						loadVersion(versionNode);
					}
				}
			}
		}

		for (pugi::xml_node childNode = node.first_child(); childNode; childNode = childNode.next_sibling()) {
			if (as_lower_str(childNode.name()) != "clients") {
				continue;
			}

			for (pugi::xml_node versionNode = childNode.first_child(); versionNode; versionNode = versionNode.next_sibling()) {
				if (as_lower_str(versionNode.name()) == "client") {
					loadVersionExtensions(versionNode);
				}
			}
		}
	}

	// Assign a default if there isn't one.
	if (!latest_version && !client_versions.empty()) {
		latest_version = client_versions.begin()->second;
	}

	// Load the data directory info
	try {
		const auto versions = nlohmann::json::parse(g_settings.getString(Config::ASSETS_DATA_DIRS));
		for (const auto& versionInfo : versions) {
			ClientVersion* version = get(versionInfo.at("id").get<std::string>());
			if (version == nullptr) {
				continue;
			}
			version->setClientPath(wxstr(versionInfo.at("path").get<std::string>()));
		}
	} catch (const nlohmann::json::exception&) {
		// pass
		;
	}
}

void ClientVersion::unloadVersions() {
	for (auto it = client_versions.begin(); it != client_versions.end(); ++it) {
		delete it->second;
	}
	client_versions.clear();
	client_version_order.clear();
	latest_version = nullptr;
	otb_versions.clear();
}

void ClientVersion::loadOTBInfo(pugi::xml_node otbNode) {
	if (as_lower_str(otbNode.name()) != "otb") {
		return;
	}

	pugi::xml_attribute attribute;
	if (!(attribute = otbNode.attribute("client"))) {
		wxLogError("Node 'otb' must contain 'client' tag.");
		return;
	}

	OtbVersion otb = { "", OTB_VERSION_3, CLIENT_VERSION_NONE };
	otb.name = attribute.as_string();
	if (!(attribute = otbNode.attribute("id"))) {
		wxLogError("Node 'otb' must contain 'id' tag.");
		return;
	}

	otb.id = static_cast<ClientVersionID>(attribute.as_int());
	if (!(attribute = otbNode.attribute("version"))) {
		wxLogError("Node 'otb' must contain 'version' tag.");
		return;
	}

	auto versionId = static_cast<OtbFormatVersion>(attribute.as_uint());
	if (versionId < OTB_VERSION_1 || versionId > OTB_VERSION_3) {
		wxLogError("Node 'otb' unrecognized format version (version 1..3 supported).");
		return;
	}

	otb.format_version = versionId;
	otb_versions[otb.name] = otb;
}

void ClientVersion::loadVersion(pugi::xml_node versionNode) {
	pugi::xml_attribute attribute;
	if (!(attribute = versionNode.attribute("name"))) {
		wxLogError("Node 'client' must contain 'name', 'data_directory' and 'otb' tags.");
		return;
	}

	const std::string& versionName = attribute.as_string();
	if (!(attribute = versionNode.attribute("data_directory"))) {
		wxLogError("Node 'client' must contain 'name', 'data_directory' and 'otb' tags.");
		return;
	}

	const std::string& dataPath = attribute.as_string();
	if (!(attribute = versionNode.attribute("otb"))) {
		wxLogError("Node 'client' must contain 'name', 'data_directory' and 'otb' tags.");
		return;
	}

	const std::string& otbVersionName = attribute.as_string();
	if (otb_versions.find(otbVersionName) == otb_versions.end()) {
		wxLogError("Node 'client' 'otb' tag is invalid (couldn't find this otb version).");
		return;
	}

	auto* version = newd ClientVersion(otb_versions[otbVersionName], versionName, wxstr(dataPath));

	bool should_be_default = versionNode.attribute("default").as_bool();
	version->visible = versionNode.attribute("visible").as_bool();

	for (pugi::xml_node childNode = versionNode.first_child(); childNode; childNode = childNode.next_sibling()) {
		const std::string& childName = as_lower_str(childNode.name());
		if (childName == "otbm") {
			if (!(attribute = childNode.attribute("version"))) {
				wxLogError("Node 'otbm' missing version.");
				continue;
			}

			int32_t otbmVersion = attribute.as_int() - 1;
			if (otbmVersion < MAP_OTBM_1 || otbmVersion > MAP_OTBM_4) {
				wxLogError("Node 'otbm' unsupported version.");
				continue;
			}

			if (childNode.attribute("preffered").as_bool() || version->preferred_map_version == MAP_OTBM_UNKNOWN) {
				version->preferred_map_version = static_cast<MapVersionID>(otbmVersion);
			}
			version->map_versions_supported.push_back(version->preferred_map_version);
		} else if (childName == "fucked_up_charges") {
			version->usesFuckedUpCharges = true;
		} else if (childName == "data") {

			if (!(attribute = childNode.attribute("format"))) {
				wxLogError("Node 'data' does not have 'format' tag.");
				continue;
			}

			const std::string& format = attribute.as_string();
			ClientData client_data = { DAT_FORMAT_74, 0, 0 };
			if (format == "7.4") {
				client_data.datFormat = DAT_FORMAT_74;
			} else if (format == "7.55") {
				client_data.datFormat = DAT_FORMAT_755;
			} else if (format == "7.8") {
				client_data.datFormat = DAT_FORMAT_78;
			} else if (format == "8.6") {
				client_data.datFormat = DAT_FORMAT_86;
			} else if (format == "9.6") {
				client_data.datFormat = DAT_FORMAT_96;
			} else if (format == "10.10") {
				client_data.datFormat = DAT_FORMAT_1010;
			} else if (format == "10.50") {
				client_data.datFormat = DAT_FORMAT_1050;
			} else if (format == "10.57") {
				client_data.datFormat = DAT_FORMAT_1057;
			} else {
				wxLogError("Node 'data' 'format' is invalid (7.4, 7.55, 7.8, 8.6, 9.6, 10.10, 10.50, 10.57 are supported)");
				continue;
			}

			// unsigned long is 8 bytes on Linux and the signatures are 4.
			unsigned long signature = 0;
			if (!(attribute = childNode.attribute("dat")) || !wxString(attribute.as_string(), wxConvUTF8).ToULong(&signature, 16)) {
				wxLogError("Node 'data' 'dat' tag is not hex-formatted.");
				continue;
			}
			client_data.datSignature = static_cast<uint32_t>(signature);

			if (!(attribute = childNode.attribute("spr")) || !wxString(attribute.as_string(), wxConvUTF8).ToULong(&signature, 16)) {
				wxLogError("Node 'data' 'spr' tag is not hex-formatted.");
				continue;
			}
			client_data.sprSignature = static_cast<uint32_t>(signature);

			version->data_versions.push_back(client_data);
		}
	}

	if (client_versions[version->getID()]) {
		wxLogError("Duplicate version id %i, discarding version '%s'.", version->getID(), version->name);
		delete version;
		return;
	}

	client_versions[version->getID()] = version;
	client_version_order.push_back(version);
	if (should_be_default) {
		latest_version = version;
	}
}

void ClientVersion::loadVersionExtensions(pugi::xml_node versionNode) {
	pugi::xml_attribute attribute;
	if (!(attribute = versionNode.attribute("name"))) {
		// Error has already been displayed earlier, no need to show another error about the same thing
		return;
	}

	ClientVersion* version = get(attribute.as_string());
	if (!version) {
		// Same rationale as above
		return;
	}

	for (pugi::xml_node childNode = versionNode.first_child(); childNode; childNode = childNode.next_sibling()) {
		if (as_lower_str(childNode.name()) != "extensions") {
			continue;
		}

		const std::string& from = childNode.attribute("from").as_string();
		const std::string& to = childNode.attribute("to").as_string();

		ClientVersion* fromVersion = get(from);
		ClientVersion* toVersion = get(to);

		if (!fromVersion && !toVersion) {
			wxLogError("Unknown client extension data.");
			continue;
		}

		if (!fromVersion) {
			fromVersion = client_versions.begin()->second;
		}

		if (!toVersion) {
			toVersion = client_versions.rbegin()->second;
		}

		for (const auto& versionEntry : client_versions) {
			ClientVersion* version = versionEntry.second;
			if (version->getID() >= fromVersion->getID() && version->getID() <= toVersion->getID()) {
				version->extension_versions.push_back(version);
			}
		}

		std::sort(version->extension_versions.begin(), version->extension_versions.end(), VersionComparisonPredicate);
	}
}

void ClientVersion::saveVersions() {
	nlohmann::json vers_obj = nlohmann::json::array();

	for (auto i = client_versions.begin(); i != client_versions.end(); ++i) {
		ClientVersion* version = i->second;
		vers_obj.push_back({ { "id", version->getName() }, { "path", nstr(version->getClientPath().GetFullPath()) } });
	}
	g_settings.setString(Config::ASSETS_DATA_DIRS, vers_obj.dump());
}

// Client version class

ClientVersion::ClientVersion(OtbVersion otb, std::string versionName, wxString path) :
	otb(std::move(otb)),
	name(std::move(versionName)),
	visible(false),
	preferred_map_version(MAP_OTBM_UNKNOWN),
	data_path(std::move(path)) {
	////
}

ClientVersion* ClientVersion::get(ClientVersionID id) {
	auto i = client_versions.find(id);
	if (i == client_versions.end()) {
		return nullptr;
	}
	return i->second;
}

ClientVersion* ClientVersion::get(const std::string& id) {
	for (auto i = client_versions.begin(); i != client_versions.end(); ++i) {
		if (i->second->getName() == id) {
			return i->second;
		}
	}
	return nullptr;
}

ClientVersionList ClientVersion::getAllVisible() {
	ClientVersionList l;
	for (ClientVersion* version : client_version_order) {
		if (version->isVisible()) {
			l.push_back(version);
		}
	}
	return l;
}

ClientVersionList ClientVersion::getAllForOTBMVersion(MapVersionID id) {
	ClientVersionList list;
	for (ClientVersion* version : client_version_order) {
		if (version->isVisible()) {
			for (auto v = version->map_versions_supported.begin(); v != version->map_versions_supported.end(); ++v) {
				if (*v == id) {
					list.push_back(version);
				}
			}
		}
	}
	return list;
}

ClientVersion* ClientVersion::getLatestVersion() {
	return latest_version;
}

namespace {
	// OTFI files name the DAT/SPR relative to the client folder. A name that
	// resolves outside that folder (via "..", an absolute path or a link) would
	// make a copied workspace read files it does not contain.
	bool StaysInsideClientFolder(const wxString& clientDirectory, const wxFileName& resource) {
		std::error_code error;
		const auto root = std::filesystem::weakly_canonical(PathEncoding::FromUtf8(clientDirectory.ToStdString(wxConvUTF8)), error);
		if (error) {
			return false;
		}
		const auto file = std::filesystem::weakly_canonical(PathEncoding::FromUtf8(resource.GetFullPath().ToStdString(wxConvUTF8)), error);
		if (error) {
			return false;
		}
		const auto relative = file.lexically_relative(root);
		return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
	}
}

bool ClientVersion::inspectPath(const FileName& requestedPath, PathMatch& match, wxString& error) {
	// wxFileName(const wxString&) interprets a path without a trailing separator
	// as a file name. Folder pickers return exactly that form, which previously
	// made GetPath() drop the final directory (for example, "860"). Keep the
	// selection explicitly as a directory so both detection and loading use the
	// same root.
	FileName candidatePath = FileName::DirName(requestedPath.GetFullPath());
	candidatePath.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE);
	if (!candidatePath.DirExists()) {
		error = "The selected client folder does not exist or cannot be read.";
		return false;
	}

	const wxString clientDirectory = candidatePath.GetPath(wxPATH_GET_VOLUME | wxPATH_GET_SEPARATOR);
	wxFileName metadata(clientDirectory, wxString(ASSETS_NAME) + ".dat");
	wxFileName sprites(clientDirectory, wxString(ASSETS_NAME) + ".spr");
	wxDir directory(clientDirectory);
	wxString otfiFile;
	if (directory.GetFirst(&otfiFile, "*.otfi", wxDIR_FILES)) {
		const wxFileName otfi(clientDirectory, otfiFile);
		try {
			const OTMLDocumentPtr document = OTMLDocument::parse(otfi.GetFullPath().ToStdString());
			if (document && document->size() != 0 && document->hasChildAt("DatSpr")) {
				const OTMLNodePtr node = document->get("DatSpr");
				metadata = wxFileName(clientDirectory, wxstr(node->valueAt<std::string>("metadata-file", std::string(ASSETS_NAME) + ".dat")));
				sprites = wxFileName(clientDirectory, wxstr(node->valueAt<std::string>("sprites-file", std::string(ASSETS_NAME) + ".spr")));
			} else {
				error = wxString::Format("The OTML file '%s' does not contain a valid 'DatSpr' configuration.", otfi.GetFullPath());
				return false;
			}
		} catch (const std::exception& e) {
			error = wxString::Format("Failed to parse OTML file %s: %s", otfi.GetFullPath(), wxString::FromUTF8(e.what()));
			return false;
		} catch (...) {
			error = wxString::Format("Unknown exception parsing OTML file %s", otfi.GetFullPath());
			return false;
		}
	}

	if (!metadata.FileExists() || !sprites.FileExists()) {
		error = "The selected folder does not contain a supported DAT/SPR client or OTC .otfi layout.";
		return false;
	}
	if (!StaysInsideClientFolder(clientDirectory, metadata) || !StaysInsideClientFolder(clientDirectory, sprites)) {
		error = "The client's .otfi names DAT/SPR files outside the client folder.";
		return false;
	}

	FileReadHandle metadataFile(nstr(metadata.GetFullPath()));
	FileReadHandle spritesFile(nstr(sprites.GetFullPath()));
	uint32_t metadataSignature = 0;
	uint32_t spritesSignature = 0;
	if (!metadataFile.isOk() || !metadataFile.getU32(metadataSignature) || !spritesFile.isOk() || !spritesFile.getU32(spritesSignature)) {
		error = "Could not read the DAT/SPR signatures from the selected client folder.";
		return false;
	}

	if (client_version_order.empty()) {
		error = "NexaMap client profiles could not be loaded because clients.xml was not found. Please ensure the 'data' directory is located alongside NexaMap Editor.";
		return false;
	}

	std::vector<ClientVersion*> matches;
	for (ClientVersion* version : client_version_order) {
		const bool matchesVersion = std::any_of(version->data_versions.begin(), version->data_versions.end(), [&](const ClientData& data) {
			return data.datSignature == metadataSignature && data.sprSignature == spritesSignature;
		});
		if (matchesVersion) {
			matches.push_back(version);
		}
	}
	if (matches.empty()) {
		error = wxString::Format(
			"No NexaMap client profile matches this folder (DAT %08X, SPR %08X).",
			metadataSignature,
			spritesSignature
		);
		return false;
	}

	ClientVersion* selected = matches.front();
	const ClientVersionID preferred = static_cast<ClientVersionID>(g_settings.getInteger(Config::DEFAULT_CLIENT_VERSION));
	const auto preferredMatch = std::find_if(matches.begin(), matches.end(), [&](const ClientVersion* version) {
		return version->getID() == preferred;
	});
	if (preferredMatch != matches.end()) {
		selected = *preferredMatch;
	}

	match.version = selected;
	match.clientPath = candidatePath;
	match.metadataPath = metadata;
	match.spritesPath = sprites;
	return true;
}

ClientVersion* ClientVersion::detectFromPath(const FileName& requestedPath, wxString& error) {
	PathMatch match;
	if (!inspectPath(requestedPath, match, error)) {
		return nullptr;
	}
	match.version->client_path = match.clientPath;
	match.version->metadata_path = match.metadataPath;
	match.version->sprites_path = match.spritesPath;
	return match.version;
}

FileName ClientVersion::getDataPath() const {
	wxString basePath = g_gui.GetDataDirectory();
	if (!wxFileName(basePath).DirExists()) {
		basePath = g_gui.getFoundDataDirectory();
	}
	return basePath + data_path + FileName::GetPathSeparator();
}

FileName ClientVersion::getLocalDataPath() const {
	FileName f = g_gui.GetLocalDataDirectory() + data_path + FileName::GetPathSeparator();
	f.Mkdir(0755, wxPATH_MKDIR_FULL);
	return f;
}

bool ClientVersion::hasValidPaths() {
	if (!client_path.DirExists()) {
		return false;
	}

	wxDir dir(client_path.GetPath(wxPATH_GET_VOLUME | wxPATH_GET_SEPARATOR));
	wxString otfi_file;
	metadata_path = wxFileName(client_path.GetFullPath(), wxString(ASSETS_NAME) + ".dat");
	sprites_path = wxFileName(client_path.GetFullPath(), wxString(ASSETS_NAME) + ".spr");

	if (dir.GetFirst(&otfi_file, "*.otfi", wxDIR_FILES)) {
		wxFileName otfi(client_path.GetFullPath(), otfi_file);
		try {
			OTMLDocumentPtr doc = OTMLDocument::parse(otfi.GetFullPath().ToStdString());
			if (doc && doc->size() != 0 && doc->hasChildAt("DatSpr")) {
				OTMLNodePtr node = doc->get("DatSpr");
				auto metadata = node->valueAt<std::string>("metadata-file", std::string(ASSETS_NAME) + ".dat");
				auto sprites = node->valueAt<std::string>("sprites-file", std::string(ASSETS_NAME) + ".spr");
				metadata_path = wxFileName(client_path.GetFullPath(), wxString(metadata));
				sprites_path = wxFileName(client_path.GetFullPath(), wxString(sprites));
			} else {
				return false;
			}
		} catch (const std::exception& e) {
			wxLogWarning("Failed to parse OTML file %s: %s", otfi.GetFullPath(), wxString::FromUTF8(e.what()));
			return false;
		} catch (...) {
			wxLogWarning("Unknown exception parsing OTML file %s", otfi.GetFullPath());
			return false;
		}
	}

	if (!metadata_path.FileExists() || !sprites_path.FileExists()) {
		return false;
	}

	if (!g_settings.getInteger(Config::CHECK_SIGNATURES)) {
		return true;
	}

	// Peek the version of the files
	FileReadHandle dat_file(static_cast<const char*>(metadata_path.GetFullPath().mb_str()));
	if (!dat_file.isOk()) {
		wxLogError("Could not open metadata file.");
		return false;
	}

	uint32_t datSignature;
	dat_file.getU32(datSignature);
	dat_file.close();

	FileReadHandle spr_file(static_cast<const char*>(sprites_path.GetFullPath().mb_str()));
	if (!spr_file.isOk()) {
		wxLogError("Could not open sprites file.");
		return false;
	}

	uint32_t sprSignature;
	spr_file.getU32(sprSignature);
	spr_file.close();

	for (const auto& clientData : data_versions) {
		if (clientData.sprSignature == sprSignature && clientData.datSignature == datSignature) {
			return true;
		}
	}

	wxString message = "Signatures are incorrect.\n";
	message << "Metadata signature: %X\n";
	message << "Sprites signature: %X";
	wxLogError(wxString::Format(message, datSignature, sprSignature));
	return false;
}

bool ClientVersion::loadValidPaths() {
	while (!hasValidPaths()) {
		wxString message = "Could not locate metadata and/or sprite files, please navigate to your client assets %s installation folder.\n";
		message << "Attempted metadata file: %s\n";
		message << "Attempted sprites file: %s\n";

		g_gui.PopupDialog("Error", wxString::Format(message, name, metadata_path.GetFullPath(), sprites_path.GetFullPath()), wxOK);

		wxString dirHelpText("Select assets directory.");
		wxDirDialog file_dlg(nullptr, dirHelpText, "", wxDD_DIR_MUST_EXIST);
		int ok = file_dlg.ShowModal();
		if (ok == wxID_CANCEL) {
			return false;
		}

		client_path.Assign(file_dlg.GetPath() + FileName::GetPathSeparator());
	}

	ClientVersion::saveVersions();

	return true;
}

DatFormat ClientVersion::getDatFormatForSignature(uint32_t signature) const {
	for (auto iter = data_versions.begin(); iter != data_versions.end(); ++iter) {
		if (iter->datSignature == signature) {
			return iter->datFormat;
		}
	}

	return DAT_FORMAT_UNKNOWN;
}

std::string ClientVersion::getName() const {
	return name;
}

ClientVersionID ClientVersion::getID() const {
	return otb.id;
}

bool ClientVersion::isVisible() const {
	return visible;
}

void ClientVersion::setClientPath(const FileName& dir) {
	client_path.Assign(dir);
}

MapVersionID ClientVersion::getPrefferedMapVersionID() const {
	return preferred_map_version;
}

OtbVersion ClientVersion::getOTBVersion() const {
	return otb;
}

ClientVersionList ClientVersion::getExtensionsSupported() const {
	return extension_versions;
}

ClientVersionList ClientVersion::getAllVersionsSupportedForClientVersion(ClientVersion* clientVersion) {
	ClientVersionList versionList;
	for (const auto& versionEntry : client_versions) {
		ClientVersion* version = versionEntry.second;
		for (ClientVersion* checkVersion : version->getExtensionsSupported()) {
			if (clientVersion == checkVersion) {
				versionList.push_back(version);
			}
		}
	}
	std::sort(versionList.begin(), versionList.end(), VersionComparisonPredicate);
	return versionList;
}
