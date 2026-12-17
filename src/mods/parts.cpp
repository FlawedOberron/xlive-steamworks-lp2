#include "core/memtag.h"
#include "mods/parts.h"
#include "mods/lp2.h"

#include "api/xsession.h"
#include "core/content.h"
#include "core/transfer.h"
#include "core/config.h"
#include "core/json.h"
#include "core/log.h"
#include "core/memberdata.h"
#include "core/steam.h"
#include "core/users.h"
#include "core/utils.h"
#include "mods/package.h"

#include <windows.h>
#include <shlobj.h>

#include <wctype.h>

#include <stdarg.h>
#include <stdio.h>
#include <ctype.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <memory>
#include <map>
#include <set>
#include <mutex>

// Part sets come from the Blender exporter (lp2-tools/lp2_blender_export.py): a folder
// LPC_<id>\ with lpc.json {"id", "name", "faction", "parts": {"body": {"file", "template"}}}
// and the .rModel files, dropped into Parts\ as is or zipped. Zips are unpacked into
// ModCache\parts\<id>\ (refreshed when the zip changes); folders are used in place.

namespace xls::mods {

namespace {

const char* const kSlotNames[kPartSlotCount] = {"head", "body", "back", "legs"};
const int kSlotBack = 2;
const char* const kFactions[] = {"RND", "FJ", "SPE", "NEV", "FF"}; // index = the game's faction byte
const char* const kCacheVersion = "lp2-parts 1";
const size_t kNameMaxBytes = 43;

std::once_flag g_once;
std::vector<PartSet> g_sets;

// An rModel whose bone, texture name and material tables lie inside the file (a model can come from another player;
// BuildLpcEntries and PatchMaterials write into these). In 64 bits: a 32-bit offset + count * size wraps.
bool IsModel(const Bytes& b)
{
	if (b.size() <= 0x80 || memcmp(b.data(), "MOD\0", 4) != 0) {
		return false;
	}
	auto inside = [&](uint32_t at, uint64_t count, uint32_t each) { return count == 0 || (uint64_t)at + count * each <= b.size(); };
	uint16_t bones = *(const uint16_t*)&b[0x06], materials = *(const uint16_t*)&b[0x0a];
	uint32_t textures = *(const uint32_t*)&b[0x1c], oBones = *(const uint32_t*)&b[0x24], oTextures = *(const uint32_t*)&b[0x2c];
	return inside(oBones, bones, 24 + 64) && inside(oTextures, textures, 64) &&
	       inside(oTextures, (uint64_t)textures * 64 + (uint64_t)materials * 160, 1);
}

std::string ZipStamp(const std::wstring& zip)
{
	WIN32_FILE_ATTRIBUTE_DATA a{};
	GetFileAttributesExW(zip.c_str(), GetFileExInfoStandard, &a);
	char buf[160];
	snprintf(buf, sizeof(buf), "%s size %lu:%lu time %lu:%lu", kCacheVersion, a.nFileSizeHigh, a.nFileSizeLow,
	         a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime);
	return buf;
}

// lpc.json -> set (models still unchecked); false with a logged reason when unusable.
bool ParseManifest(const Bytes& text, const std::wstring& source, PartSet* set)
{
	Json root;
	std::string error;
	if (!Json::Parse(std::string(text.begin(), text.end()), root, &error)) {
		XLS_LOG_WARN("mods: parts %ls: lpc.json: %s", source.c_str(), error.c_str());
		return false;
	}
	set->id = root["id"].GetString(std::string());
	set->name = root["name"].GetString(std::string());
	set->faction = root["faction"].GetString("ALL");
	set->uid = root["uid"].GetString(std::string());
	set->version = (int)root["version"].GetInt(0);
	set->packed = root["packed"].GetInt(0);
	set->source = source;
	bool idOk = !set->id.empty() && std::all_of(set->id.begin(), set->id.end(), [](char c) { return isalnum((unsigned char)c) != 0; });
	if (!idOk) {
		XLS_LOG_WARN("mods: parts %ls: \"id\" must be letters and digits.", source.c_str());
		return false;
	}
	if (set->name.empty() || set->name.size() > kNameMaxBytes) {
		XLS_LOG_WARN("mods: parts %ls: \"name\" must be 1-%zu bytes.", source.c_str(), kNameMaxBytes);
		return false;
	}
	// "colours": "ABD" or ["A", "B", "D"] (menu order); older "colour": "B" = that one only
	std::string letters;
	const Json& cs = root["colours"];
	if (cs.IsArray()) {
		for (size_t i = 0; i < cs.Size(); i++) {
			letters += cs.At(i).GetString("");
		}
	}
	else {
		letters = cs.GetString(root["colour"].GetString("A"));
	}
	for (char c : letters) {
		int v = toupper((unsigned char)c) - 'A';
		if (v >= 0 && v < 4 && std::find(set->colours.begin(), set->colours.end(), v) == set->colours.end()) {
			set->colours.push_back(v);
		}
	}
	if (set->colours.empty()) {
		set->colours.push_back(0);
	}
	set->colour = set->colours[0];
	set->factionIndex = -1;
	if (_stricmp(set->faction.c_str(), "ALL") != 0) {
		for (int i = 0; i < (int)(sizeof(kFactions) / sizeof(kFactions[0])); i++) {
			if (_stricmp(set->faction.c_str(), kFactions[i]) == 0) {
				set->factionIndex = i;
			}
		}
		if (set->factionIndex < 0) {
			XLS_LOG_WARN("mods: parts %ls: unknown faction \"%s\".", source.c_str(), set->faction.c_str());
			return false;
		}
	}
	return true;
}

// Set bundle: the files a set is made of (lpc.json, its models and textures; flat names), sorted
// by lower-case name: "LPCB" u32 count, then per file u16 name length, name, u32 size, data. Its
// FNV-1a 64 (16 hex) names the content on every PC. Players send each other part bundles (only = a
// PartSlot): that part's files and an lpc.json cut down to it, so a player wearing one part of a
// big set gets only that part, and editing one part leaves the others' hashes alone.
const size_t kMaxBundle = 64u << 20;

// dir's lpc.json with "parts" cut down to part s (compact; the same text on every PC).
bool PartManifest(const std::wstring& dir, int s, Bytes* out)
{
	Bytes text;
	Json root;
	std::string error;
	if (!ReadWholeFile(dir + L"lpc.json", &text) || !Json::Parse(std::string(text.begin(), text.end()), root, &error) || !root.IsObject()) {
		return false;
	}
	std::string json = "{";
	for (const auto& item : root.Items()) {
		json += (json.size() > 1 ? "," : "") + Json::Quote(item.first) + ":";
		if (item.first == "parts") {
			// the slot names as the manifest spells them ("Body" and "body" both load)
			std::string part;
			for (const auto& p : item.second.Items()) {
				if (_stricmp(p.first.c_str(), kSlotNames[s]) == 0) {
					part = Json::Quote(p.first) + ":" + p.second.Write();
				}
			}
			json += "{" + part + "}";
		}
		else {
			json += item.second.Write();
		}
	}
	json += "}";
	out->assign(json.begin(), json.end());
	return true;
}

bool MakeBundle(const std::wstring& dir, const PartSet& set, Bytes* out, int only = -1)
{
	Bytes manifest;
	if (only >= 0 && !PartManifest(dir, only, &manifest)) {
		return false;
	}
	std::map<std::string, std::wstring> files; // lower-case name -> path
	auto add = [&](const std::wstring& path) {
		std::wstring leaf = path.substr(path.find_last_of(L"\\/") + 1);
		std::string name = WideToUtf8(leaf.c_str());
		std::string lower = name;
		for (char& c : lower) {
			c = (char)tolower((unsigned char)c);
		}
		files[lower] = path;
	};
	add(dir + L"lpc.json");
	for (int s = 0; s < kPartSlotCount; s++) {
		if (only >= 0 && s != only) {
			continue;
		}
		if (!set.models[s].empty()) {
			add(set.models[s]);
		}
		if (!set.chains[s].empty()) {
			add(set.chains[s]);
		}
		if (!set.chainCols[s].empty()) {
			add(set.chainCols[s]);
		}
		for (const auto& t : set.textures[s]) {
			add(t.second);
		}
	}
	out->assign({'L', 'P', 'C', 'B'});
	auto put32 = [&](uint32_t v) {
		for (int i = 0; i < 4; i++) {
			out->push_back((uint8_t)(v >> (i * 8)));
		}
	};
	put32((uint32_t)files.size());
	for (const auto& f : files) {
		Bytes data;
		if (only >= 0 && f.first == "lpc.json") {
			data = manifest;
		}
		else if (!ReadWholeFile(f.second, &data)) {
			return false;
		}
		if (out->size() + data.size() > kMaxBundle) {
			return false;
		}
		out->push_back((uint8_t)f.first.size());
		out->push_back((uint8_t)(f.first.size() >> 8));
		out->insert(out->end(), f.first.begin(), f.first.end());
		put32((uint32_t)data.size());
		out->insert(out->end(), data.begin(), data.end());
	}
	return true;
}

std::string BundleHash(const Bytes& bundle)
{
	uint64_t h = Fnv1a64(bundle.data(), bundle.size());
	char text[17];
	snprintf(text, sizeof(text), "%016llx", (unsigned long long)h);
	return text;
}

// A file name inside a bundle someone else sent: a plain, printable name that Windows can't read as something else
// (no folders, drive letters, ".." or device names such as CON / NUL / COM1, no trailing dot or space).
bool BundleNameSafe(const std::string& name)
{
	if (name.empty() || name.size() > 100 || name.back() == '.' || name.back() == ' ' || name.find("..") != std::string::npos) {
		return false;
	}
	for (char c : name) {
		if (c < 0x20 || c > 0x7e || strchr("/\\:*?\"<>|", c)) {
			return false;
		}
	}
	std::string stem = name.substr(0, name.find('.'));
	for (char& c : stem) {
		c = (char)toupper((unsigned char)c);
	}
	static const char* const kDevices[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8",
	                                       "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
	for (const char* d : kDevices) {
		if (stem == d) {
			return false;
		}
	}
	return true;
}

// Writes a bundle's files into dir (flat, plain names only). The whole bundle is parsed and checked first, nothing is
// written unless all of it passes: at most 64 files, each named once, lpc.json (small) or a file that starts like an
// rModel, rTexture, rChain or rChainCol (what MakeBundle packs); anything else (a program, a script) refuses it.
bool UnpackBundle(const Bytes& b, const std::wstring& dir)
{
	if (b.size() < 8 || memcmp(b.data(), "LPCB", 4) != 0) {
		return false;
	}
	auto get32 = [&](size_t o) { return (uint32_t)b[o] | (uint32_t)b[o + 1] << 8 | (uint32_t)b[o + 2] << 16 | (uint32_t)b[o + 3] << 24; };
	uint32_t count = get32(4);
	if (count == 0 || count > 64) {
		return false;
	}
	struct Item {
		std::string name;
		size_t at, size;
	};
	std::vector<Item> items;
	std::set<std::string> seen;
	bool manifest = false;
	size_t o = 8;
	for (uint32_t i = 0; i < count; i++) {
		if (o + 2 > b.size()) {
			return false;
		}
		size_t n = b[o] | b[o + 1] << 8;
		if (o + 2 + n + 4 > b.size()) {
			return false;
		}
		std::string name((const char*)&b[o + 2], n);
		uint32_t size = get32(o + 2 + n);
		o += 2 + n + 4;
		if (!BundleNameSafe(name) || size > b.size() - o) {
			return false;
		}
		std::string lower = name;
		for (char& c : lower) {
			c = (char)tolower((unsigned char)c);
		}
		if (!seen.insert(lower).second) {
			return false;
		}
		const uint8_t* data = &b[o];
		if (lower == "lpc.json") {
			manifest = true;
			if (size > (256u << 10)) {
				return false;
			}
		}
		else if (size < 16 || (memcmp(data, "MOD\0", 4) != 0 && memcmp(data, "TEX\0", 4) != 0 && memcmp(data, "CHN\0", 4) != 0 &&
		                       memcmp(data, "CCL\0", 4) != 0)) {
			XLS_LOG_WARN("mods: parts: a bundle's %s is not an rModel, rTexture, rChain or rChainCol; bundle refused.", name.c_str());
			return false;
		}
		items.push_back({name, o, size});
		o += size;
	}
	if (o != b.size() || !manifest) {
		return false;
	}
	SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
	for (const Item& it : items) {
		if (!WriteWholeFile(dir + Utf8ToWide(it.name.c_str()), Bytes(b.begin() + it.at, b.begin() + it.at + it.size))) {
			return false;
		}
	}
	return true;
}

// rChainCol: u32 count at 0x08, 64-byte shapes from 0x10 (u16 joint a at +4, i16 joint b at +6, -1 = none).
// Returns the first joint a shape uses that the rModel has no bone for (bones: u16 count at 0x06,
// 24-byte records from the offset at 0x24, u8 joint id first), -1 when all are there.
int ChainColMissingJoint(const Bytes& col, const Bytes& model)
{
	if (model.size() < 0x28 || col.size() < 16) {
		return 0;
	}
	uint16_t bones = *(const uint16_t*)&model[6];
	uint32_t at = *(const uint32_t*)&model[0x24];
	bool has[256] = {};
	for (uint32_t i = 0; i < bones && at + i * 24 < model.size(); i++) {
		has[model[at + i * 24]] = true;
	}
	uint32_t count = *(const uint32_t*)&col[8];
	for (uint32_t k = 0; k < count && 16 + k * 64 + 8 <= col.size(); k++) {
		const uint8_t* r = &col[16 + k * 64];
		for (int16_t j : {*(const int16_t*)(r + 4), *(const int16_t*)(r + 6)}) {
			if (j != -1 && (j < 0 || j > 255 || !has[j])) {
				return j;
			}
		}
	}
	return -1;
}

void LoadFolder(const std::wstring& dir, const std::wstring& label, std::vector<PartSet>* into = nullptr)
{
	Bytes text;
	if (!ReadWholeFile(dir + L"lpc.json", &text)) {
		return; // not a part set
	}
	PartSet set;
	if (!ParseManifest(text, label, &set)) {
		return;
	}
	Json root;
	std::string error;
	Json::Parse(std::string(text.begin(), text.end()), root, &error);
	int count = 0;
	for (int s = 0; s < kPartSlotCount; s++) {
		const Json& part = root["parts"][kSlotNames[s]];
		if (part.IsNull()) {
			continue;
		}
		std::string file = part["file"].GetString(std::string(kSlotNames[s]) + ".rModel");
		if (file.find_first_of("/\\:") != std::string::npos) {
			XLS_LOG_WARN("mods: parts %ls: %s: file must be a plain name.", label.c_str(), kSlotNames[s]);
			continue;
		}
		std::wstring path = dir + Utf8ToWide(file.c_str());
		Bytes model;
		if (!ReadWholeFile(path, &model) || !IsModel(model)) {
			XLS_LOG_WARN("mods: parts %ls: %s: %s is missing or not an rModel.", label.c_str(), kSlotNames[s], file.c_str());
			continue;
		}
		set.models[s] = path;
		set.templates[s] = part["template"].GetString(std::string());
		set.lore[s] = (int)std::min<int64_t>(std::max<int64_t>(part["lore"].GetInt(root["lore"].GetInt(0)), 0), 2);
		set.noEffects[s] = _stricmp(part["effects"].GetString(std::string()).c_str(), "none") == 0;
		if (s == kSlotBack && part["weapon_offset"].IsArray()) {
			const auto& xyz = part["weapon_offset"].Elements();
			if (xyz.size() == 3) {
				for (int k = 0; k < 3; k++) {
					set.weaponOffsetXyz[k] = (float)xyz[k].GetNumber(0.0);
				}
				set.weaponOffset = true;
			}
			else {
				XLS_LOG_WARN("mods: parts %ls: back: weapon_offset must be [x, y, z].", label.c_str());
			}
		}
		std::string chain = part["chain"].GetString(std::string());
		if (!chain.empty()) {
			Bytes head;
			std::wstring cp = dir + Utf8ToWide(chain.c_str());
			if (chain.find_first_of("/\\:") != std::string::npos || !ReadWholeFile(cp, &head) || head.size() < 16 || memcmp(head.data(), "CHN\0", 4) != 0) {
				XLS_LOG_WARN("mods: parts %ls: %s: chain %s is missing or not an rChain (plain file name).", label.c_str(), kSlotNames[s], chain.c_str());
			}
			else {
				set.chains[s] = cp;
			}
		}
		std::string chainCol = part["chaincol"].GetString(std::string());
		if (!chainCol.empty()) {
			Bytes head;
			std::wstring cp = dir + Utf8ToWide(chainCol.c_str());
			if (chainCol.find_first_of("/\\:") != std::string::npos || !ReadWholeFile(cp, &head) || head.size() < 16 || memcmp(head.data(), "CCL\0", 4) != 0) {
				XLS_LOG_WARN("mods: parts %ls: %s: chaincol %s is missing or not an rChainCol (plain file name).", label.c_str(), kSlotNames[s], chainCol.c_str());
			}
			else if (int j = ChainColMissingJoint(head, model); j >= 0) {
				// the game looks every shape's joint up on the part's model and crashes on a miss
				XLS_LOG_WARN("mods: parts %ls: %s: chaincol %s uses joint %d, which the model does not have; skipped.", label.c_str(), kSlotNames[s], chainCol.c_str(), j);
			}
			else {
				set.chainCols[s] = cp;
			}
		}
		for (const auto& tex : part["textures"].Items()) {
			std::string f = tex.second.GetString(std::string());
			if (f.empty() || f.find_first_of("/\\:") != std::string::npos) {
				XLS_LOG_WARN("mods: parts %ls: %s: texture %s must be a plain file name.", label.c_str(), kSlotNames[s], tex.first.c_str());
				continue;
			}
			std::wstring tp = dir + Utf8ToWide(f.c_str());
			Bytes head;
			if (!ReadWholeFile(tp, &head) || head.size() < 0x14 || memcmp(head.data(), "TEX\0", 4) != 0) {
				XLS_LOG_WARN("mods: parts %ls: %s: %s is missing or not an rTexture.", label.c_str(), kSlotNames[s], f.c_str());
				continue;
			}
			set.textures[s].push_back({tex.first, tp});
		}
		for (const auto& byColour : part["material_overrides"].Items()) {
			int c = byColour.first.size() == 1 ? toupper((unsigned char)byColour.first[0]) - 'A' : -1;
			if (c < 0 || c > 3) {
				XLS_LOG_WARN("mods: parts %ls: %s: material_overrides key \"%s\" is not A-D.", label.c_str(), kSlotNames[s], byColour.first.c_str());
				continue;
			}
			for (const auto& byMaterial : byColour.second.Items()) {
				int m = byMaterial.first == "*" ? -1 : atoi(byMaterial.first.c_str());
				for (const auto& byWord : byMaterial.second.Items()) {
					// named: spec_power (word 18, highlight size: low = broad sheen, high = pinpoint),
					// spec_colour (words 20-22, specular RGB multiplier; a number or [r, g, b]);
					// or a raw word index
					std::vector<std::pair<int, double>> words;
					const Json& v = byWord.second;
					if (byWord.first == "spec_power") {
						if (v.IsNumber()) {
							words.push_back({18, v.GetNumber(0)});
						}
					}
					else if (byWord.first == "spec_colour") {
						for (int i = 0; i < 3; i++) {
							const Json& e = v.IsArray() && v.Size() == 3 ? v.At(i) : v;
							if (e.IsNumber()) {
								words.push_back({20 + i, e.GetNumber(0)});
							}
						}
					}
					else if (!byWord.first.empty() && isdigit((unsigned char)byWord.first[0])) {
						if (v.IsNumber()) {
							words.push_back({atoi(byWord.first.c_str()), v.GetNumber(0)});
						}
					}
					else {
						XLS_LOG_WARN("mods: parts %ls: %s: unknown material setting \"%s\".", label.c_str(), kSlotNames[s], byWord.first.c_str());
					}
					for (const auto& w : words) {
						if (w.first < 0 || w.first >= 40) {
							continue;
						}
						MaterialOverride o;
						o.colour = c;
						o.material = m;
						o.word = w.first;
						o.value = (float)w.second;
						set.overrides[s].push_back(o);
					}
				}
			}
		}
		count++;
	}
	if (count == 0) {
		XLS_LOG_WARN("mods: parts %ls: no usable parts, skipped.", label.c_str());
		return;
	}
	std::vector<PartSet>* target = into ? into : &g_sets;
	// Parts received from other players are one part each, under their set's id: copied into Parts, a set's
	// head, body, back and legs come as separate folders with the same id. One that adds parts the other
	// lacks gets its own id (<id>-<part>); the same part twice is a real clash.
	for (bool renamed = false;;) {
		const PartSet* clash = nullptr;
		for (const PartSet& other : *target) {
			if (_stricmp(other.id.c_str(), set.id.c_str()) == 0) {
				clash = &other;
			}
		}
		if (!clash) {
			break;
		}
		int first = -1;
		bool overlap = false;
		for (int s = 0; s < kPartSlotCount; s++) {
			overlap = overlap || (!set.models[s].empty() && !clash->models[s].empty());
			first = first < 0 && !set.models[s].empty() ? s : first;
		}
		if (overlap || renamed || first < 0) {
			XLS_LOG_WARN("mods: parts %ls: id \"%s\" already used by %ls, skipped.", label.c_str(), set.id.c_str(), clash->source.c_str());
			return;
		}
		XLS_LOG_INFO("mods: parts %ls: id \"%s\" is also %ls's (other parts): loaded as \"%s-%s\".", label.c_str(), set.id.c_str(), clash->source.c_str(),
		             set.id.c_str(), kSlotNames[first]);
		set.id += std::string("-") + kSlotNames[first];
		renamed = true;
	}
	std::string slots;
	for (int s = 0; s < kPartSlotCount; s++) {
		if (!set.models[s].empty()) {
			slots += (slots.empty() ? "" : ", ") + std::string(kSlotNames[s]);
		}
	}
	Bytes bundle;
	if (MakeBundle(dir, set, &bundle)) {
		set.hash = BundleHash(bundle);
	}
	for (int s = 0; s < kPartSlotCount; s++) {
		if (!set.models[s].empty() && MakeBundle(dir, set, &bundle, s)) {
			set.partHash[s] = BundleHash(bundle);
		}
		else if (!set.models[s].empty()) {
			XLS_LOG_WARN("mods: parts %ls: %s is over %zu MB; other players won't get it.", label.c_str(), kSlotNames[s], kMaxBundle >> 20);
		}
	}
	XLS_LOG_INFO("mods: part set \"%s\" (%s, %s, %s): %s.", set.name.c_str(), set.id.c_str(), set.faction.c_str(), set.hash.c_str(), slots.c_str());
	target->push_back(set);
}

void LoadZip(const std::wstring& file)
{
	std::wstring zipPath = Cfg().partsDir + file;
	Zip zip;
	if (!zip.Open(zipPath)) {
		XLS_LOG_WARN("mods: parts %ls: not a readable zip, skipped.", file.c_str());
		return;
	}
	// lpc.json at the top or one folder down (a zipped LPC_<id> folder)
	const ZipEntry* manifest = nullptr;
	std::string prefix;
	for (const ZipEntry& e : zip.Entries()) {
		size_t slash = e.name.find('/');
		std::string leaf = e.name.substr(e.name.find_last_of('/') + 1);
		if (_stricmp(leaf.c_str(), "lpc.json") == 0 && (slash == std::string::npos || slash == e.name.size() - 9)) {
			manifest = &e;
			prefix = e.name.substr(0, e.name.size() - 8);
			break;
		}
	}
	Bytes text;
	PartSet probe;
	if (!manifest || !zip.Read(*manifest, &text) || !ParseManifest(text, file, &probe)) {
		XLS_LOG_WARN("mods: parts %ls: no valid lpc.json, skipped.", file.c_str());
		return;
	}
	std::wstring dir = Cfg().modCacheDir + L"parts\\" + Utf8ToWide(probe.id.c_str()) + L"\\";
	std::string stamp = ZipStamp(zipPath);
	Bytes old;
	if (!(ReadWholeFile(dir + L"stamp.txt", &old) && std::string(old.begin(), old.end()) == stamp)) {
		int files = 0;
		for (const ZipEntry& e : zip.Entries()) {
			if (e.name.compare(0, prefix.size(), prefix) != 0 || e.name.back() == '/') {
				continue;
			}
			std::string rel = e.name.substr(prefix.size());
			if (rel.find('/') != std::string::npos || rel.find("..") != std::string::npos) {
				continue; // the set's files are flat
			}
			Bytes data;
			if (!zip.Read(e, &data) || !WriteWholeFile(dir + Utf8ToWide(rel.c_str()), data)) {
				XLS_LOG_WARN("mods: parts %ls: cannot unpack %s.", file.c_str(), e.name.c_str());
				return;
			}
			files++;
		}
		WriteWholeFile(dir + L"stamp.txt", Bytes(stamp.begin(), stamp.end()));
		XLS_LOG_INFO("mods: parts %ls: unpacked %d files.", file.c_str(), files);
	}
	LoadFolder(dir, file);
	if (!g_sets.empty() && g_sets.back().id == probe.id) {
		g_sets.back().source = zipPath;
	}
}

std::vector<std::wstring> List(const std::wstring& dir, bool folders)
{
	std::vector<std::wstring> out;
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW((dir + (folders ? L"*" : L"*.zip")).c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) {
		return out;
	}
	do {
		bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if (isDir == folders && wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
			out.push_back(fd.cFileName);
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	std::sort(out.begin(), out.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
	return out;
}

std::wstring BuildMysterySet();
std::wstring BuildTrainingSet();

void Load()
{
	ConfigEnsureLoaded();
	std::wstring mystery = BuildMysterySet();
	if (!mystery.empty()) {
		LoadFolder(mystery, L"built-in ? man");
	}
	std::wstring training = BuildTrainingSet();
	if (!training.empty()) {
		LoadFolder(training, L"built-in training soldier");
	}
	for (const std::wstring& d : List(Cfg().partsDir, true)) {
		LoadFolder(Cfg().partsDir + d + L"\\", d);
	}
	for (const std::wstring& z : List(Cfg().partsDir, false)) {
		LoadZip(z);
	}
	XLS_LOG_INFO("mods: parts: %zu custom part set(s) registered.", g_sets.size());
}

// --- Generated DLC packages (the C++ side of lp2-tools/dlcpart.py).
//
// The game shows DLC part slots 20-69 one by one in each category's list and loads slot n of a
// category from <package>\Content\nativePC\arcXmlTmpPC\CustomParts\<pfx>2e<nn>.arc (also seen as
// 0e) plus the colour archive <pfx>2e<nn>00.arc, with the names in the package's sname.bin. Model
// paths inside are remapped to model\hm\hmf6\<pfx>f6<nn>\... (FUN_00f664b0), and DLC parts always
// wear colour A. A package per part keeps sname.bin under the 1024 bytes the game reads.

const char* const kPrefixes[kPartSlotCount] = {"hd", "bd", "bk", "lg"};

// The "? man": the stand-in the game shows for a part it can't load (set 0x0f, CustomParts\<pfx>0f00.arc,
// model\hm\hmf2\...; its colour lives in the main archive, so as an ordinary part id 0 it would crash).
// Built into a set from the player's own game files at start, so every player has the identical set
// (same hash: nothing to transfer) and can wear it. Templates are the hm28 parts its sounds come from,
// without their lamps and with an empty chain (the stand-in has no cloth).
std::wstring BuildMysterySet()
{
	const int kGen = 1;
	std::wstring dir = Cfg().modCacheDir + L"parts\\builtin\\LPC_mystery\\";
	std::wstring src = ExeDirectory() + L"nativePC\\arcXmlTmpPC\\CustomParts\\";
	Bytes stamp;
	if (ReadWholeFile(dir + L"gen.txt", &stamp) && std::string(stamp.begin(), stamp.end()) == std::to_string(kGen)) {
		return dir;
	}
	Bytes chain;
	{
		Bytes raw;
		std::vector<ArcEntry> ents;
		if (ReadWholeFile(src + L"hd2800.arc", &raw) && ArcRead(raw, &ents)) {
			for (const ArcEntry& e : ents) {
				if (e.classHash == ClassHash("rChain")) {
					chain = e.data;
				}
			}
		}
	}
	std::string parts;
	for (int s = 0; s < kPartSlotCount; s++) {
		Bytes raw;
		std::vector<ArcEntry> ents;
		std::wstring arc = src + Utf8ToWide(kPrefixes[s]) + L"0f00.arc";
		if (!ReadWholeFile(arc, &raw) || !ArcRead(raw, &ents)) {
			XLS_LOG_WARN("mods: parts: ? man: %ls missing, not built.", arc.c_str());
			return std::wstring();
		}
		std::string cat = kSlotNames[s];
		std::string textures;
		bool model = false;
		for (const ArcEntry& e : ents) {
			std::string file;
			if (e.classHash == ClassHash("rModel")) {
				file = cat + ".rModel";
				model = true;
			}
			else if (e.classHash == ClassHash("rTexture")) {
				for (const char* role : {"BM-00_A", "NM-00", "MM-00"}) {
					size_t n = strlen(role);
					if (e.name.size() > n && _stricmp(e.name.c_str() + e.name.size() - n, role) == 0) {
						std::string key = role[0] == 'B' ? "BM_A" : std::string(role, 2);
						file = cat + "_" + key + ".rTexture";
						textures += std::string(textures.empty() ? "" : ", ") + "\"" + key + "\": \"" + file + "\"";
					}
				}
			}
			if (!file.empty()) {
				WriteWholeFile(dir + Utf8ToWide(file.c_str()), e.data);
			}
		}
		if (!model) {
			return std::wstring();
		}
		parts += std::string(parts.empty() ? "" : ",\n") + "  \"" + cat + "\": {\"file\": \"" + cat + ".rModel\", \"template\": \"" + kPrefixes[s] +
		         "2800.rModel\", \"effects\": \"none\"" + (chain.empty() ? "" : ", \"chain\": \"empty.rChain\"") + ", \"textures\": {" + textures + "}}";
	}
	if (!chain.empty()) {
		WriteWholeFile(dir + L"empty.rChain", chain);
	}
	std::string json = "{\n \"id\": \"mystery\",\n \"name\": \"? Man\",\n \"parts\": {\n" + parts + "\n }\n}\n";
	WriteWholeFile(dir + L"lpc.json", Bytes(json.begin(), json.end()));
	std::string g = std::to_string(kGen);
	WriteWholeFile(dir + L"gen.txt", Bytes(g.begin(), g.end()));
	XLS_LOG_INFO("mods: parts: built the ? man set from the game's stand-in parts.");
	return dir;
}
// The training soldier (Advanced Training's AI, model\hm\hm3a in autoArc\uHm6d.arc): the stock 2501 parts (set 0x05,
// variant 1; same models and normal maps) in its own colours, which no stock colour letter has (the back's is colour B).
// Built from the player's own files at start like the ? man, so every player has the identical set.
std::wstring BuildTrainingSet()
{
	const int kGen = 1;
	std::wstring dir = Cfg().modCacheDir + L"parts\\builtin\\LPC_training\\";
	std::wstring parts = ExeDirectory() + L"nativePC\\arcXmlTmpPC\\CustomParts\\";
	Bytes stamp;
	if (ReadWholeFile(dir + L"gen.txt", &stamp) && std::string(stamp.begin(), stamp.end()) == std::to_string(kGen)) {
		return dir;
	}
	Bytes raw;
	std::vector<ArcEntry> soldier;
	std::wstring soldierArc = ExeDirectory() + L"nativePC\\arcLp2Xml\\autoArc\\uHm6d.arc";
	if (!ReadWholeFile(soldierArc, &raw) || !ArcRead(raw, &soldier)) {
		XLS_LOG_WARN("mods: parts: training soldier: %ls missing, not built.", soldierArc.c_str());
		return std::wstring();
	}
	std::string json;
	for (int s = 0; s < kPartSlotCount; s++) {
		std::string cat = kSlotNames[s], tmpl = std::string(kPrefixes[s]) + "2501";
		const ArcEntry* colour = nullptr;
		for (const ArcEntry& e : soldier) {
			if (e.classHash == ClassHash("rTexture") && _stricmp(e.name.c_str(), ("model\\hm\\hm3a\\" + tmpl + "_BM-00_A").c_str()) == 0) {
				colour = &e;
			}
		}
		std::vector<ArcEntry> ents;
		const ArcEntry* model = nullptr;
		if (ReadWholeFile(parts + Utf8ToWide(tmpl.c_str()) + L".arc", &raw) && ArcRead(raw, &ents)) {
			for (const ArcEntry& e : ents) {
				if (e.classHash == ClassHash("rModel") && _stricmp(e.name.c_str(), ("model\\hm\\hm25\\" + tmpl + "\\" + tmpl).c_str()) == 0) {
					model = &e;
				}
			}
		}
		if (!colour || !model) {
			XLS_LOG_WARN("mods: parts: training soldier: no %s %s, not built.", tmpl.c_str(), colour ? "model" : "colour texture");
			return std::wstring();
		}
		WriteWholeFile(dir + Utf8ToWide((cat + ".rModel").c_str()), model->data);
		WriteWholeFile(dir + Utf8ToWide((cat + "_BM_A.rTexture").c_str()), colour->data);
		json += std::string(json.empty() ? "" : ",\n") + "  \"" + cat + "\": {\"file\": \"" + cat + ".rModel\", \"template\": \"" + tmpl +
		        ".rModel\", \"textures\": {\"BM_A\": \"" + cat + "_BM_A.rTexture\"}}";
	}
	json = "{\n \"id\": \"training\",\n \"name\": \"Training Soldier\",\n \"parts\": {\n" + json + "\n }\n}\n";
	WriteWholeFile(dir + L"lpc.json", Bytes(json.begin(), json.end()));
	std::string g = std::to_string(kGen);
	WriteWholeFile(dir + L"gen.txt", Bytes(g.begin(), g.end()));
	XLS_LOG_INFO("mods: parts: built the training soldier set from uHm6d.arc and the 2501 parts.");
	return dir;
}
const int kSnameCategory[kPartSlotCount] = {1, 2, 3, 4};  // head, body, back, legs
const int kSnameFloats[kPartSlotCount] = {3, 3, 12, 0};
const int kCarrierItem = 69; // the carrier's default slot (saves from before the per-loadout aliases)
const int kAliasFirst = 20;  // carrier aliases: two DLC slots per faction (5) and loadout (2), 20-39
const int kAliasCount = 20;

bool IsCarrierItem(int item)
{
	return item == kCarrierItem || (item >= kAliasFirst && item < kAliasFirst + kAliasCount);
}

// The aliases a faction's loadout wears (save: part ids at game +0x50794 + (faction + loadout*5)*8).
// Two per loadout, worn in turn: a set switch then changes the archive name, so the game frees the
// old set's archive and opens the new one (same name: it hands the old one back).
int AliasItem(int faction, int loadout, int alt)
{
	return kAliasFirst + (((faction < 0 || faction > 4 ? 0 : faction) * 2 + (loadout & 1)) * 2) + (alt & 1);
}

// The slot a choice is kept under: a loadout's two aliases share one.
int ChoiceItem(int item)
{
	return item >= kAliasFirst && item < kAliasFirst + kAliasCount ? item & ~1 : item;
}
const char* const kGenVersion = "lp2-partpkg 15";

std::once_flag g_pkgOnce;
std::vector<PartPackage> g_packages;

void ReplaceAll(std::string* s, const std::string& from, const std::string& to)
{
	for (size_t at = s->find(from); at != std::string::npos; at = s->find(from, at + to.size())) {
		s->replace(at, from.size(), to);
	}
}

void ReplaceAll(Bytes* b, const std::string& from, const std::string& to)
{
	if (b->size() < from.size()) {
		return;
	}
	for (size_t i = 0; i + from.size() <= b->size(); i++) {
		if (memcmp(b->data() + i, from.data(), from.size()) == 0) {
			memcpy(b->data() + i, to.data(), to.size()); // same length: offsets stay valid
			i += from.size() - 1;
		}
	}
}

std::string Hex2(int v)
{
	char t[4];
	snprintf(t, sizeof(t), "%02x", v & 0xff);
	return t;
}

// Clones one template archive into a DLC one: renames (same length), the exported model in place
// of the template's, and (colour archives) the chosen colour texture renamed to colour A.
bool EndsWith(const std::string& s, const std::string& tail)
{
	return s.size() >= tail.size() && _stricmp(s.c_str() + s.size() - tail.size(), tail.c_str()) == 0;
}

// An rEffectProvider that starts no effects (26 stock parts carry this one, e.g. bd2c00; it names no
// files): stands in for the template's when a set drops its effects (the 29xx parts' lamps).
const char kEmptyEffectProvider[] =
	"\x58\x46\x53\x00\x08\x00\x60\x00\x04\x00\x00\x00\x28\x01\x00\x00\x10\x00\x00\x00\x48\x00\x00\x00\x80\x00\x00\x00\xb8\x00\x00\x00"
	"\x4c\xce\x03\x4b\x02\x00\x00\x00\xd8\x00\x00\x00\x01\x00\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\xe4\x00\x00\x00\x01\x00\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x5f\xdd\x51\x32\x02\x00\x00\x00"
	"\xed\x00\x00\x00\x01\x00\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xf9\x00\x00\x00\x01\x00\x04\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x41\x4d\x13\x71\x02\x00\x00\x00\x06\x01\x00\x00\x03\x00\x01\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x12\x01\x00\x00\x02\xa0\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\xc7\xd8\xd8\x6f\x01\x00\x00\x00\x1a\x01\x00\x00\x01\x00\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x6d\x45\x66\x66\x65\x63\x74\x49\x6e\x66\x6f\x00\x6d\x45\x32\x44\x49\x6e\x66\x6f\x00\x6d\x45\x66"
	"\x66\x65\x63\x74\x4c\x69\x73\x74\x00\x6d\x4d\x6f\x74\x53\x79\x6e\x63\x4c\x69\x73\x74\x00\x6d\x41\x75\x74\x6f\x44\x65\x6c\x65\x74"
	"\x65\x00\x6d\x70\x41\x72\x72\x61\x79\x00\x6d\x47\x72\x6f\x75\x70\x41\x72\x72\x61\x79\x00\x00\x00\x01\x00\x00\x00\x5b\x00\x00\x00"
	"\x01\x00\x00\x00\x03\x00\x01\x00\x2e\x00\x00\x00\x01\x00\x00\x00\x05\x00\x02\x00\x0d\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x01\x00\x00\x00\x05\x00\x03\x00\x0d\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x07\x00\x04\x00\x19\x00"
	"\x00\x00\x01\x00\x00\x00\x05\x00\x05\x00\x0d\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00";

bool CloneArc(const std::wstring& src, const std::wstring& dst, const std::vector<std::pair<std::string, std::string>>& pairs,
              const std::string& modelName, const Bytes* model, const std::string& colourFrom,
              const std::vector<std::pair<std::string, const Bytes*>>& textures = {}, const Bytes* chain = nullptr, const Bytes* chainCol = nullptr,
              bool noEffects = false)
{
	Bytes file;
	std::vector<ArcEntry> entries;
	if (!ReadWholeFile(src, &file) || !ArcRead(file, &entries)) {
		return false;
	}
	// the set's own rChain replaces the template's beside the model (the game loads the chain from
	// the model's path, so the stand-in model must carry it, not just the lpc copy)
	auto own = [&](const char* cls, const Bytes* data) {
		if (!data) {
			return;
		}
		auto it = std::find_if(entries.begin(), entries.end(), [&](const ArcEntry& e) {
			return e.classHash == ClassHash(cls) && e.name == modelName;
		});
		if (it == entries.end()) {
			ArcEntry c{};
			c.name = modelName;
			c.classHash = ClassHash(cls);
			entries.push_back(c);
			it = entries.end() - 1;
		}
		it->data = *data;
	};
	own("rChain", chain);
	own("rChainCol", chainCol);
	for (ArcEntry& e : entries) {
		if (model && e.name == modelName && e.classHash == ClassHash("rModel")) {
			e.data = *model;
		}
		if (noEffects && e.classHash == ClassHash("rEffectProvider")) {
			e.data.assign(kEmptyEffectProvider, kEmptyEffectProvider + sizeof(kEmptyEffectProvider) - 1);
		}
		if (e.classHash == ClassHash("rTexture")) {
			for (const auto& t : textures) {
				if (EndsWith(e.name, t.first)) {
					e.data = *t.second; // custom texture in place of the template's (name kept)
				}
			}
		}
		for (const auto& p : pairs) {
			ReplaceAll(&e.name, p.first, p.second);
			ReplaceAll(&e.data, p.first, p.second);
		}
		if (!colourFrom.empty()) {
			ReplaceAll(&e.name, colourFrom, "_BM-00_A");
			ReplaceAll(&e.data, colourFrom, "_BM-00_A");
		}
	}
	return WriteWholeFile(dst, ArcWrite(entries));
}

std::string SnameBin(const std::vector<int>& slots, int item, const std::string& name)
{
	char line[16];
	snprintf(line, sizeof(line), "%02d\r\n", (int)slots.size());
	std::string t = std::string("\xef\xbb\xbf") + line;
	for (int slot : slots) {
		snprintf(line, sizeof(line), "%02d\r\n%02d\r\n", kSnameCategory[slot], item);
		t += line;
		for (int i = 0; i < 7; i++) {
			t += name + "\r\n";
		}
		for (int i = 0; i < kSnameFloats[slot]; i++) {
			t += "0\r\n";
		}
	}
	return t; // the game reads 1024 bytes: 4 entries of "Custom set" are about 340
}

std::string FileStamp(const std::wstring& path)
{
	WIN32_FILE_ATTRIBUTE_DATA a{};
	GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a);
	char buf[96];
	snprintf(buf, sizeof(buf), "%lu:%lu %lu:%lu", a.nFileSizeHigh, a.nFileSizeLow, a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime);
	return buf;
}


// The weapon carried on the back hangs from the back part's joint 100 (every stock back model has it, each at its
// own place: bk2002 (0, 20, -36.6), bk2100 (-4.5, 6.6, -39.2) in its parent's space, model units = cm). The rModel
// keeps n bone records (24 bytes: u8 joint, u8 parent, ...) at header +0x24, then n local matrices (16 floats, the
// translation at 12-14). Moving that translation moves the weapon; the mount has no skinned vertices.
bool MoveWeaponMount(Bytes* model, const float xyz[3])
{
	if (model->size() < 0x80 || memcmp(model->data(), "MOD\0", 4) != 0) {
		return false;
	}
	uint16_t n = *(uint16_t*)(model->data() + 6);
	uint32_t bones = *(uint32_t*)(model->data() + 0x24);
	if ((uint64_t)bones + n * (24 + 64) > model->size()) {
		return false;
	}
	for (uint16_t i = 0; i < n; i++) {
		if (model->data()[bones + i * 24] == 100) {
			float* local = (float*)(model->data() + bones + n * 24 + i * 64);
			for (int k = 0; k < 3; k++) {
				local[12 + k] += xyz[k];
			}
			return true;
		}
	}
	return false;
}

// The carrier route: the part's model and every texture it names under a path of our own
// (model\hm\lpc\<hash>\<pfx><hash>...), added to the slot's DLC archives (the part lookup only
// searches loaded archives). Texture names in the model sit in fixed 64-byte records, so they can
// be rewritten to any name that fits.
bool BuildLpcEntries(const std::string& base, const Bytes& modelIn, const std::vector<ArcEntry>& textures, const std::string& tmpl,
                     const std::string& colourName, std::vector<ArcEntry>* archive)
{
	Bytes model = modelIn;
	if (model.size() < 0x80) {
		return false;
	}
	uint32_t ntex = *(uint32_t*)(model.data() + 0x1C);
	uint32_t oTex = *(uint32_t*)(model.data() + 0x2C);
	if ((uint64_t)oTex + (uint64_t)ntex * 64 > model.size()) {
		return false;
	}
	for (uint32_t i = 0; i < ntex; i++) {
		char* rec = (char*)model.data() + oTex + i * 64;
		std::string name(rec, strnlen(rec, 64));
		const ArcEntry* tex = nullptr;
		for (const ArcEntry& e : textures) {
			if (_stricmp(e.name.c_str(), name.c_str()) == 0) {
				tex = &e;
			}
		}
		bool isColour = name.find("_BM-00") != std::string::npos && name.find(tmpl) != std::string::npos;
		if (isColour) {
			for (const ArcEntry& e : textures) {
				if (_stricmp(e.name.c_str(), colourName.c_str()) == 0) {
					tex = &e;
				}
			}
		}
		if (!tex) {
			continue; // not one of the part's own textures: keep the game's path
		}
		size_t at = name.rfind(tmpl);
		std::string tail = at == std::string::npos ? "_" + std::to_string(i) : name.substr(at + tmpl.size());
		if (isColour) {
			tail = "_BM-00_A";
		}
		std::string loose = base + tail;
		if (loose.size() >= 64) {
			return false;
		}
		memset(rec, 0, 64);
		memcpy(rec, loose.data(), loose.size());
		ArcEntry t = *tex;
		t.name = loose;
		archive->push_back(t);
	}
	// the colour map is also asked for on its own (kind 1): always provide it
	for (const ArcEntry& e : textures) {
		if (_stricmp(e.name.c_str(), colourName.c_str()) == 0) {
			ArcEntry c = e;
			c.name = base + "_BM-00_A";
			archive->push_back(c);
		}
	}
	ArcEntry m;
	m.name = base;
	m.classHash = ClassHash("rModel");
	m.flags = 0;
	m.data = model;
	archive->push_back(m);
	return true;
}

// Applies one colour's material overrides to a model copy (material records: 160 bytes each after
// the texture names; count u16 @0x0a, texture count u32 @0x1c, texture table @0x2c).
bool PatchMaterials(Bytes* model, const std::vector<MaterialOverride>& overrides, int colour)
{
	if (model->size() < 0x30) {
		return false;
	}
	uint16_t nmat = *(uint16_t*)(model->data() + 0x0a);
	uint32_t ntex = *(uint32_t*)(model->data() + 0x1c);
	uint32_t oTex = *(uint32_t*)(model->data() + 0x2c);
	uint64_t matEnd = (uint64_t)oTex + (uint64_t)ntex * 64 + (uint64_t)nmat * 160;
	if (matEnd > model->size()) {
		return false;
	}
	size_t oMat = (size_t)(matEnd - (uint64_t)nmat * 160);
	for (const MaterialOverride& o : overrides) {
		if (o.colour != colour || o.material >= nmat) {
			continue;
		}
		for (int m = 0; m < nmat; m++) {
			if (o.material == m || (o.material < 0 && (*(uint32_t*)(model->data() + oMat + m * 160) & 0xff) == 0x43)) {
				memcpy(model->data() + oMat + m * 160 + o.word * 4, &o.value, 4); // "*": lit materials only (type byte 0x43)
			}
		}
	}
	return true;
}

// carrierTok (carrier builds): the set's own 6-character stand-in for the slot's <pfx>0e45 / 2e45 /
// f645 names, so the effect provider, extra models and textures differ between the carrier's sets
// (the game caches resources by name). Same length as the names it replaces.
bool BuildPackage(const PartSet& set, int slot, int item, PartPackage* out, const std::string& carrierTok = std::string())
{
	bool carrierBuild = !carrierTok.empty();
	std::string tmpl = set.templates[slot];
	size_t dot = tmpl.find('.');
	if (dot != std::string::npos) {
		tmpl.resize(dot);
	}
	if (tmpl.size() != 6 || _strnicmp(tmpl.c_str(), kPrefixes[slot], 2) != 0) {
		XLS_LOG_WARN("mods: parts %s: %s: template \"%s\" is not a %s part.", set.id.c_str(), kSlotNames[slot], tmpl.c_str(), kPrefixes[slot]);
		return false;
	}
	for (char& c : tmpl) {
		c = (char)tolower((unsigned char)c);
	}
	std::string pfx = tmpl.substr(0, 2), sset = tmpl.substr(2, 2), svar = tmpl.substr(4, 2);
	char hash[16];
	std::string hkey = set.id + ":" + kSlotNames[slot];
	snprintf(hash, sizeof(hash), "%08x", Fnv1a32(hkey.data(), hkey.size()));
	std::string lpcBase = "model\\hm\\lpc\\" + std::string(hash) + "\\" + pfx + hash;
	std::wstring srcDir = ExeDirectory() + L"nativePC\\arcXmlTmpPC\\CustomParts\\";
	std::wstring root = Cfg().modCacheDir + L"parts\\pkg\\" + Utf8ToWide(set.id.c_str()) + L"_" + Utf8ToWide(kSlotNames[slot]) + (carrierBuild ? L"_c\\" : L"\\");
	std::wstring dstDir = root + L"Content\\nativePC\\arcXmlTmpPC\\CustomParts\\";
	char stampBuf[256];
	snprintf(stampBuf, sizeof(stampBuf), "%s item %d colour %d template %s model %s", kGenVersion, item, set.colour, tmpl.c_str(), FileStamp(set.models[slot]).c_str());
	std::string stamp = std::string(stampBuf) + (carrierBuild ? " token " + carrierTok : "") + (set.noEffects[slot] ? " noeffects" : "");
	if (slot == kSlotBack && set.weaponOffset) {
		char ob[96];
		snprintf(ob, sizeof(ob), " weapon %g,%g,%g", set.weaponOffsetXyz[0], set.weaponOffsetXyz[1], set.weaponOffsetXyz[2]);
		stamp += ob;
	}
	for (const auto& t : set.textures[slot]) {
		stamp += " " + t.first + "=" + FileStamp(t.second);
	}
	for (const std::wstring* f : {&set.chains[slot], &set.chainCols[slot]}) {
		if (!f->empty()) {
			stamp += " " + WideToUtf8(f->substr(f->find_last_of(L"\\/") + 1).c_str()) + "=" + FileStamp(*f);
		}
	}
	for (const MaterialOverride& o : set.overrides[slot]) {
		char ob[64];
		snprintf(ob, sizeof(ob), " m%c%d.%d=%g", 'A' + o.colour, o.material, o.word, o.value);
		stamp += ob;
	}
	Bytes old;
	bool fresh = ReadWholeFile(root + L"stamp.txt", &old) && std::string(old.begin(), old.end()) == stamp;
	if (!fresh) {
		Bytes model;
		if (!ReadWholeFile(set.models[slot], &model)) {
			return false;
		}
		if (slot == kSlotBack && set.weaponOffset && !MoveWeaponMount(&model, set.weaponOffsetXyz)) {
			XLS_LOG_WARN("mods: parts %s: back: the model has no weapon mount (joint 100); weapon_offset ignored.", set.id.c_str());
		}
		std::string modelName = "model\\hm\\hm" + sset + "\\" + tmpl + "\\" + tmpl;
		static const char kColours[] = "ABCD";
		// custom textures: normal map and mask in the main archive, the colour map (the chosen
		// letter's, else BM_A) in the colour archive; names as in the template (pre-rename)
		std::vector<Bytes> texData;
		texData.reserve(8);
		std::vector<std::pair<std::string, const Bytes*>> mainTex, colourTex;
		auto find = [&](const char* role) -> const std::wstring* {
			for (const auto& t : set.textures[slot]) {
				if (_stricmp(t.first.c_str(), role) == 0) {
					return &t.second;
				}
			}
			return nullptr;
		};
		auto add = [&](const std::wstring* path, std::vector<std::pair<std::string, const Bytes*>>* list, const std::string& tail) {
			if (!path) {
				return;
			}
			texData.emplace_back();
			if (ReadWholeFile(*path, &texData.back())) {
				list->push_back({tail, &texData.back()});
			}
		};
		add(find("NM"), &mainTex, tmpl + "_NM-00");
		add(find("MM"), &mainTex, tmpl + "_MM-00");
		{
			char role[8] = "BM_A";
			role[3] = kColours[set.colour];
			const std::wstring* bm = find(role);
			add(bm ? bm : find("BM_A"), &colourTex, tmpl + "_BM-00_" + kColours[set.colour]);
		}
		Bytes ownChain;
		const Bytes* chainData = !set.chains[slot].empty() && ReadWholeFile(set.chains[slot], &ownChain) ? &ownChain : nullptr;
		Bytes ownCol;
		const Bytes* colData = !set.chainCols[slot].empty() && ReadWholeFile(set.chainCols[slot], &ownCol) ? &ownCol : nullptr;
		for (int dset : {0x0e, 0x2e}) {
			std::string d = Hex2(dset), dv = Hex2(item);
			std::vector<std::pair<std::string, std::string>> pairs = {
				{modelName, "model\\hm\\hmf6\\" + (carrierBuild ? carrierTok : pfx + "f6" + dv) + "\\" + (carrierBuild ? carrierTok : pfx + "f6" + dv)},
				{"hm" + sset + "\\" + tmpl, "hm" + d + "\\" + (carrierBuild ? carrierTok : pfx + d + dv)},
				{tmpl, carrierBuild ? carrierTok : pfx + d + dv},
			};
			std::wstring tag = Utf8ToWide((pfx + d + dv).c_str());
			if (!CloneArc(srcDir + Utf8ToWide(tmpl.c_str()) + L".arc", dstDir + tag + L".arc", pairs, modelName, &model, std::string(), mainTex, chainData, colData, set.noEffects[slot])) {
				XLS_LOG_WARN("mods: parts %s: %s: cannot clone %s.arc.", set.id.c_str(), kSlotNames[slot], tmpl.c_str());
				return false;
			}
			// colour: the chosen variant's texture archive becomes colour A
			std::wstring colourSrc = srcDir + Utf8ToWide(tmpl.c_str()) + Utf8ToWide(Hex2(set.colour).c_str()) + L".arc";
			std::string from = std::string("_BM-00_") + kColours[set.colour];
			if (!CloneArc(colourSrc, dstDir + tag + L"00.arc", pairs, std::string(), nullptr, set.colour ? from : std::string(), colourTex)) {
				XLS_LOG_WARN("mods: parts %s: %s: no colour %c archive for %s.", set.id.c_str(), kSlotNames[slot], kColours[set.colour], tmpl.c_str());
			}
			// the game opens <tag><colour>.arc for the colour worn (a missing one is a fatal error);
			// the textures come from the lpc copy, so these only have to exist: the template's
			// colour c, else a copy of colour A's
			for (int c = 1; c < 4; c++) {
				std::wstring dst = dstDir + tag + Utf8ToWide(Hex2(c).c_str()) + L".arc";
				if (!CloneArc(srcDir + Utf8ToWide((tmpl + Hex2(c)).c_str()) + L".arc", dst, pairs, std::string(), nullptr, std::string())) {
					CopyFileW((dstDir + tag + L"00.arc").c_str(), dst.c_str(), FALSE);
				}
			}
		}
		{
			// lpc copy: the template's textures (main + chosen colour archive) with ours in place
			std::vector<ArcEntry> texs, colourEntries;
			Bytes file;
			if (ReadWholeFile(srcDir + Utf8ToWide(tmpl.c_str()) + L".arc", &file)) {
				ArcRead(file, &texs);
			}
			if (ReadWholeFile(srcDir + Utf8ToWide(tmpl.c_str()) + Utf8ToWide(Hex2(set.colour).c_str()) + L".arc", &file)) {
				ArcRead(file, &colourEntries);
				texs.insert(texs.end(), colourEntries.begin(), colourEntries.end());
			}
			// bone physics: the game loads the part's rChain / rChainCol from the model's path, so
			// the lpc model gets the template's (or the set's own rChain) beside it
			std::string modelName = "model\\hm\\hm" + sset + "\\" + tmpl + "\\" + tmpl;
			std::vector<ArcEntry> chains;
			for (const ArcEntry& e : texs) {
				if ((e.classHash == ClassHash("rChain") || e.classHash == ClassHash("rChainCol")) && _stricmp(e.name.c_str(), modelName.c_str()) == 0) {
					chains.push_back(e);
				}
			}
			if (!set.chains[slot].empty()) {
				Bytes own;
				if (ReadWholeFile(set.chains[slot], &own)) {
					auto it = std::find_if(chains.begin(), chains.end(), [](const ArcEntry& e) { return e.classHash == ClassHash("rChain"); });
					if (it == chains.end()) {
						ArcEntry c{};
						c.classHash = ClassHash("rChain");
						chains.push_back(c);
						it = chains.end() - 1;
					}
					it->data = own;
				}
			}
			if (!set.chainCols[slot].empty()) {
				Bytes own;
				if (ReadWholeFile(set.chainCols[slot], &own)) {
					auto it = std::find_if(chains.begin(), chains.end(), [](const ArcEntry& e) { return e.classHash == ClassHash("rChainCol"); });
					if (it == chains.end()) {
						ArcEntry c{};
						c.classHash = ClassHash("rChainCol");
						chains.push_back(c);
						it = chains.end() - 1;
					}
					it->data = own;
				}
			}
			auto addChains = [&](std::vector<ArcEntry>* to, const std::string& name) {
				for (ArcEntry c : chains) {
					c.name = name;
					to->push_back(c);
				}
			};
			std::vector<ArcEntry> only;
			for (ArcEntry& e : texs) {
				if (e.classHash != ClassHash("rTexture")) {
					continue;
				}
				for (const auto& t : mainTex) {
					if (EndsWith(e.name, t.first)) {
						e.data = *t.second;
					}
				}
				for (const auto& t : colourTex) {
					if (EndsWith(e.name, t.first)) {
						e.data = *t.second;
					}
				}
				only.push_back(e);
			}
			std::string colourName = "model\\hm\\hm" + sset + "\\" + tmpl + "\\" + tmpl + "_BM-00_" + kColours[set.colour];
			std::vector<ArcEntry> lpc;
			if (!BuildLpcEntries(lpcBase, model, only, tmpl, colourName, &lpc)) {
				XLS_LOG_WARN("mods: parts %s: %s: lpc resources failed.", set.id.c_str(), kSlotNames[slot]);
			}
			else {
				addChains(&lpc, lpcBase);
				// every colour as <lpc>_BM-00_A..D (the path hook picks one): the part's own BM_<c>,
				// else its BM_A (a retextured part's UVs don't fit the template's colours), else the
				// template's colour c
				lpc.erase(std::remove_if(lpc.begin(), lpc.end(), [&](const ArcEntry& e) { return e.name == lpcBase + "_BM-00_A"; }), lpc.end());
				for (int c = 0; c < 4; c++) {
					std::string tail = tmpl + "_BM-00_" + kColours[c];
					char role[8] = "BM_A";
					role[3] = kColours[c];
					const std::wstring* own = find(role);
					if (!own) {
						own = find("BM_A");
					}
					std::vector<ArcEntry> ce;
					if (ReadWholeFile(srcDir + Utf8ToWide((tmpl + Hex2(c)).c_str()) + L".arc", &file)) {
						ArcRead(file, &ce);
					}
					for (ArcEntry& e : ce) {
						if (e.classHash == ClassHash("rTexture") && EndsWith(e.name, tail)) {
							Bytes data;
							if (own && ReadWholeFile(*own, &data)) {
								e.data = data;
							}
							e.name = lpcBase + "_BM-00_" + kColours[c];
							lpc.push_back(e);
							break;
						}
					}
				}
				// a model copy per colour (<lpc>_<letter>) for material overrides and its own mask /
				// normal map (texture roles MM_<letter>, NM_<letter>)
				for (int c = 0; c < 4; c++) {
					bool any = false;
					for (const MaterialOverride& o : set.overrides[slot]) {
						any |= o.colour == c;
					}
					std::string mmRole = std::string("MM_") + kColours[c], nmRole = std::string("NM_") + kColours[c];
					any |= find(mmRole.c_str()) != nullptr || find(nmRole.c_str()) != nullptr;
					if (!any) {
						continue;
					}
					auto base = std::find_if(lpc.begin(), lpc.end(), [&](const ArcEntry& e) { return e.name == lpcBase && e.classHash == ClassHash("rModel"); });
					if (base == lpc.end()) {
						break;
					}
					ArcEntry v = *base;
					v.name = lpcBase + "_" + kColours[c];
					if (!PatchMaterials(&v.data, set.overrides[slot], c)) {
						XLS_LOG_WARN("mods: parts %s: %s: material overrides for colour %c don't fit the model.", set.id.c_str(), kSlotNames[slot], kColours[c]);
						continue;
					}
					std::vector<ArcEntry> extra;
					for (const char* kindTail : {"_MM-00", "_NM-00"}) {
						const std::wstring* own = find(((kindTail[1] == 'M' ? mmRole : nmRole)).c_str());
						if (!own) {
							continue;
						}
						std::string from = lpcBase + kindTail, to = from + "_" + kColours[c];
						auto tex = std::find_if(lpc.begin(), lpc.end(), [&](const ArcEntry& e) { return e.name == from; });
						Bytes data;
						if (tex == lpc.end() || to.size() >= 64 || !ReadWholeFile(*own, &data)) {
							XLS_LOG_WARN("mods: parts %s: %s: can't use %s for colour %c.", set.id.c_str(), kSlotNames[slot], kindTail + 1, kColours[c]);
							continue;
						}
						Bytes rec(64, 0);
						memcpy(rec.data(), from.data(), from.size());
						Bytes repl(64, 0);
						memcpy(repl.data(), to.data(), to.size());
						for (size_t i = 0; i + 64 <= v.data.size(); i++) {
							if (memcmp(v.data.data() + i, rec.data(), 64) == 0) {
								memcpy(v.data.data() + i, repl.data(), 64); // the model's texture record
							}
						}
						ArcEntry t = *tex;
						t.name = to;
						t.data = data;
						extra.push_back(t);
					}
					lpc.push_back(v);
					addChains(&lpc, v.name);
					lpc.insert(lpc.end(), extra.begin(), extra.end());
				}
				// into the slot's own archives, which the game loads for a DLC part
				for (int dset : {0x0e, 0x2e}) {
					std::wstring arcPath = dstDir + Utf8ToWide((pfx + Hex2(dset) + Hex2(item)).c_str()) + L".arc";
					Bytes file;
					std::vector<ArcEntry> entries;
					if (ReadWholeFile(arcPath, &file) && ArcRead(file, &entries)) {
						entries.insert(entries.end(), lpc.begin(), lpc.end());
						WriteWholeFile(arcPath, ArcWrite(entries));
					}
				}
			}
			DeleteFileW((dstDir + L"lpc" + Utf8ToWide(hash) + L".arc").c_str()); // left by lp2-partpkg 6/7
		}
		std::string sname = SnameBin({slot}, item, set.name);
		WriteWholeFile(root + L"Content\\nativePC\\sname.bin", Bytes(sname.begin(), sname.end()));
		WriteWholeFile(root + L"stamp.txt", Bytes(stamp.begin(), stamp.end()));
		XLS_LOG_INFO("mods: parts %s: %s built as DLC slot %d (template %s, colour %c).", set.id.c_str(), kSlotNames[slot], item, tmpl.c_str(), kColours[set.colour]);
	}
	out->setId = set.id;
	out->slot = slot;
	out->item = item;
	out->root = root;
	out->lpcPath = lpcBase;
	out->colours = set.colours;
	out->faction = set.factionIndex;
	out->lore = set.lore[slot];
	out->name = set.name;
	out->carrierToken = carrierTok;
	for (const MaterialOverride& o : set.overrides[slot]) {
		out->modelVariants |= (uint8_t)(1 << o.colour);
	}
	for (const auto& t : set.textures[slot]) {
		if (t.first.size() == 4 && (t.first.compare(0, 3, "MM_") == 0 || t.first.compare(0, 3, "NM_") == 0) && t.first[3] >= 'A' && t.first[3] <= 'D') {
			out->modelVariants |= (uint8_t)(1 << (t.first[3] - 'A'));
		}
	}
	out->displayName = Utf8ToWide((set.name + " (" + kSlotNames[slot] + ")").c_str());
	std::string key = std::string("lpc:") + set.id + ":" + kSlotNames[slot];
	uint64_t h = Fnv1a64(key.data(), key.size());
	uint32_t h2 = Fnv1a32(key.data(), key.size());
	memcpy(out->contentId, "LPC", 3);
	memcpy(out->contentId + 4, &h, 8);
	memcpy(out->contentId + 12, &h2, 4);
	return true;
}

void RemoveTree(const std::wstring& dir)
{
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			std::wstring n = fd.cFileName;
			if (n == L"." || n == L"..") {
				continue;
			}
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
				RemoveTree(dir + n + L"\\");
			}
			else {
				DeleteFileW((dir + n).c_str());
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(dir.c_str());
}

// Carrier state: the per-set carrier builds per category, and the set each carrier slot wears
// (index into g_carrierSets) per slot and category: the slot is the loadout's alias (or 69), so the
// part code itself says which loadout a character wears and every lookup goes by it. Kept in
// ModCache\parts\carrier.txt as "<slot> <category> <set id>" lines; g_carrierWorn (the last set
// chosen, "<category> <set id>" lines) is worn by a slot with no choice yet.
std::vector<PartPackage> g_carrierSets[kPartSlotCount];
std::atomic<int> g_carrierWorn[kPartSlotCount];
std::mutex g_carrierMutex;
std::map<int, int> g_carrierChoice; // item * kPartSlotCount + category -> index

int CarrierWornIndex(int cat, int item)
{
	std::lock_guard<std::mutex> lock(g_carrierMutex);
	auto it = g_carrierChoice.find(ChoiceItem(item) * kPartSlotCount + cat);
	return it != g_carrierChoice.end() ? it->second : (int)g_carrierWorn[cat];
}

std::wstring LowerW(std::wstring s)
{
	for (wchar_t& c : s) {
		c = (wchar_t)towlower(c);
	}
	return s;
}

std::wstring CarrierFile()
{
	return Cfg().modCacheDir + L"parts\\carrier.txt";
}

int CarrierSetIndex(int cat, const char* id)
{
	for (size_t i = 0; i < g_carrierSets[cat].size(); i++) {
		if (g_carrierSets[cat][i].setId == id) {
			return (int)i;
		}
	}
	return -1;
}

void LoadCarrierChoice()
{
	Bytes data;
	if (!ReadWholeFile(CarrierFile(), &data)) {
		return;
	}
	std::lock_guard<std::mutex> lock(g_carrierMutex);
	std::string text(data.begin(), data.end());
	size_t pos = 0;
	while (pos < text.size()) {
		size_t end = text.find('\n', pos);
		std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
		pos = end == std::string::npos ? text.size() : end + 1;
		int item = -1;
		char cat[16], id[64];
		bool perSlot = sscanf(line.c_str(), "%d %15s %63s", &item, cat, id) == 3 && IsCarrierItem(item);
		if (!perSlot && sscanf(line.c_str(), "%15s %63s", cat, id) != 2) {
			continue;
		}
		for (int s = 0; s < kPartSlotCount; s++) {
			int i = _stricmp(cat, kSlotNames[s]) == 0 ? CarrierSetIndex(s, id) : -1;
			if (i < 0) {
				continue;
			}
			if (perSlot) {
				g_carrierChoice[ChoiceItem(item) * kPartSlotCount + s] = i;
			}
			else {
				g_carrierWorn[s] = i;
			}
		}
	}
}

// Carrier slot `item` wears set index i in category cat; saves the choices.
void PublishParts();

void SetCarrierWorn(int cat, int item, int i)
{
	{
		std::lock_guard<std::mutex> lock(g_carrierMutex);
		g_carrierChoice[ChoiceItem(item) * kPartSlotCount + cat] = i;
		g_carrierWorn[cat] = i;
		std::string text;
		for (int s = 0; s < kPartSlotCount; s++) {
			if (!g_carrierSets[s].empty()) {
				text += std::string(kSlotNames[s]) + " " + g_carrierSets[s][g_carrierWorn[s]].setId + "\n";
			}
		}
		for (const auto& c : g_carrierChoice) {
			int s = c.first % kPartSlotCount;
			char line[128];
			snprintf(line, sizeof(line), "%d %s %s\n", c.first / kPartSlotCount, kSlotNames[s], g_carrierSets[s][c.second].setId.c_str());
			text += line;
		}
		WriteWholeFile(CarrierFile(), Bytes(text.begin(), text.end()));
		XLS_LOG_INFO("mods: parts: carrier slot %d %s wears %s.", item, kSlotNames[cat], g_carrierSets[cat][i].setId.c_str());
	}
	PublishParts(); // the other players see the new choice
}

DWORD WINAPI WarmCarrierCache(LPVOID)
{
	MemScope memScope(kMemParts);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
	size_t bytes = 0;
	DWORD start = GetTickCount();
	std::vector<char> buf(1 << 20);
	for (const auto& sets : g_carrierSets) {
		for (const PartPackage& pkg : sets) {
			std::wstring dir = pkg.root + L"Content\\nativePC\\arcXmlTmpPC\\CustomParts\\";
			WIN32_FIND_DATAW fd;
			HANDLE find = FindFirstFileW((dir + L"*.arc").c_str(), &fd);
			if (find == INVALID_HANDLE_VALUE) {
				continue;
			}
			do {
				HANDLE f = CreateFileW((dir + fd.cFileName).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
				if (f == INVALID_HANDLE_VALUE) {
					continue;
				}
				DWORD got = 0;
				while (ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got) {
					bytes += got;
				}
				CloseHandle(f);
			} while (FindNextFileW(find, &fd));
			FindClose(find);
		}
	}
	XLS_LOG_INFO("mods: parts: warmed %zu MB of carrier archives in %lu ms.", bytes >> 20, (unsigned long)(GetTickCount() - start));
	return 0;
}

void PartsSyncInit();

void BuildPackages()
{
	MemScope memScope(kMemParts);
	PartsLoad();
	RemoveTree(Cfg().modCacheDir + L"parts\\loose\\"); // loose copies from lp2-partpkg 6/7
	// Sets in id order. Every set is worn through the carrier (no slot of its own any more).
	std::vector<const PartSet*> order;
	for (const PartSet& s : g_sets) {
		order.push_back(&s);
	}
	std::sort(order.begin(), order.end(), [](const PartSet* a, const PartSet* b) { return _stricmp(a->id.c_str(), b->id.c_str()) < 0; });
	// per-set slot packages from before the carrier (pkg\<id>_<category>\); carrier builds end in _c
	std::wstring pkgDir = Cfg().modCacheDir + L"parts\\pkg\\";
	WIN32_FIND_DATAW fd;
	HANDLE find = FindFirstFileW((pkgDir + L"*").c_str(), &fd);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			std::wstring n = fd.cFileName;
			if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n != L"." && n != L".." && (n.size() < 2 || n.compare(n.size() - 2, 2, L"_c") != 0) && (n.compare(0, 8, L"carrier_") != 0 || !iswdigit(n[8]))) {
				RemoveTree(pkgDir + n + L"\\");
			}
		} while (FindNextFileW(find, &fd));
		FindClose(find);
	}
	// The carrier: every set again in slot 69 (its own folder per set and category). One package per
	// category is registered with the game; opens of its part archives go to the worn set's build.
	for (int s = 0; s < kPartSlotCount; s++) {
		std::set<std::string> tokens;
		for (const PartSet* set : order) {
			// <pfx>z + 3 letters g-z (never a game part's hex name), from the set id; bumped on a clash
			std::string key = set->id + ":" + kSlotNames[s];
			uint32_t h = Fnv1a32(key.data(), key.size()) % 8000;
			std::string tok;
			do {
				tok = std::string(kPrefixes[s]) + "z" + (char)('g' + h / 400) + (char)('g' + h / 20 % 20) + (char)('g' + h % 20);
				h = (h + 1) % 8000;
			} while (!tokens.insert(tok).second);
			PartPackage pkg;
			if (!set->models[s].empty() && BuildPackage(*set, s, kCarrierItem, &pkg, tok)) {
				pkg.setHash = set->partHash[s];
				g_carrierSets[s].push_back(pkg);
			}
		}
		XLS_LOG_INFO("mods: parts: %s carrier (DLC slots %d-%d, %d) holds %zu set(s).", kSlotNames[s], kAliasFirst, kAliasFirst + kAliasCount - 1, kCarrierItem,
		             g_carrierSets[s].size());
	}
	// One package per carrier slot (the aliases and 69), shared by the categories: its sname.bin
	// and empty stand-ins for the archives; the overlay serves the worn set's archives by name
	// (PartsCarrierRedirect). The game enumerates at most 72 content packages (FUN_008722b0), so
	// one per slot and category (84) left the last legs slots unmounted. Each category keeps its
	// own record here (same root and content id); the content scan registers the folder once.
	std::vector<int> items;
	for (int i = 0; i < kAliasCount; i++) {
		items.push_back(kAliasFirst + i);
	}
	items.push_back(kCarrierItem);
	for (int item : items) {
		std::wstring root = Cfg().modCacheDir + L"parts\\pkg\\carrier_" + std::to_wstring(item) + L"\\";
		std::wstring dir = root + L"Content\\nativePC\\arcXmlTmpPC\\CustomParts\\";
		// every category, with or without sets of our own: other players' sets are worn through
		// these slots too (an empty category registers a stand-in, kept locked in our menu)
		std::vector<int> cats;
		for (int s = 0; s < kPartSlotCount; s++) {
			cats.push_back(s);
		}
		SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
		std::string key = std::string("lpc-carrier:") + std::to_string(item);
		uint64_t h = Fnv1a64(key.data(), key.size());
		uint32_t h2 = Fnv1a32(key.data(), key.size());
		for (int s : cats) {
			PartPackage reg;
			if (!g_carrierSets[s].empty()) {
				reg = g_carrierSets[s][0];
			}
			reg.slot = s;
			reg.carrier = true;
			reg.item = item;
			reg.root = root;
			for (int dset : {0x0e, 0x2e}) {
				std::string base = std::string(kPrefixes[s]) + Hex2(dset) + Hex2(item);
				for (const std::string& tail : {std::string(), std::string("00"), std::string("01"), std::string("02"), std::string("03")}) {
					std::wstring f = dir + Utf8ToWide((base + tail).c_str()) + L".arc";
					if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) {
						WriteWholeFile(f, Bytes());
					}
				}
			}
			reg.displayName = L"Custom sets " + std::to_wstring(item);
			memcpy(reg.contentId + 4, &h, 8);
			memcpy(reg.contentId + 12, &h2, 4);
			g_packages.push_back(reg);
		}
		std::string sname = SnameBin(cats, item, "Custom set");
		WriteWholeFile(root + L"Content\\nativePC\\sname.bin", Bytes(sname.begin(), sname.end()));
	}
	LoadCarrierChoice();
	PartsSyncInit();
	XLS_LOG_INFO("mods: parts: %zu part package(s) ready.", g_packages.size());
	// Warm the OS file cache with every carrier build's archives (read once, low priority), so a
	// set's first load in the menu doesn't wait on the disk (it shows nothing until loaded).
	HANDLE warm = CreateThread(nullptr, 0, WarmCarrierCache, nullptr, 0, nullptr);
	if (warm) {
		CloseHandle(warm);
	}
}

}

void PartsLoad()
{
	std::call_once(g_once, Load);
}

const std::vector<PartSet>& PartSets()
{
	PartsLoad();
	return g_sets;
}

const std::vector<PartPackage>& PartPackages()
{
	std::call_once(g_pkgOnce, BuildPackages);
	return g_packages;
}

namespace {

// Unlocks: the game keeps per-category part unlock masks in its game object (DX11 *0x18520c0,
// DX9 *0x1842020): 32 bytes each at +0x50710 head, +0x50730 body, +0x50770 back, +0x50750 legs,
// bit 0x80000000 >> (id & 31) of dword id >> 5 (FUN_007de7c0 sets one). A fresh save has the DLC
// ids locked, so a thread keeps the bits of the generated parts (id 180 + item) set; profile
// loads replace the masks, the next pass sets them again (and the save then keeps them).
const uint32_t kUnlockMask[kPartSlotCount] = {0x50710, 0x50730, 0x50770, 0x50750};

DWORD WINAPI UnlockThread(LPVOID param)
{
	MemScope memScope(kMemParts);
	uint32_t gamePtr = (uint32_t)(uintptr_t)param;
	bool logged = false;
	for (;;) {
		Sleep(2000);
		uint8_t* game = *(uint8_t**)(uintptr_t)gamePtr;
		if (!game) {
			continue;
		}
		MEMORY_BASIC_INFORMATION mbi{};
		if (!VirtualQuery(game + 0x50770, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) {
			continue;
		}
		int set = 0;
		// custom slots from before the carrier (40-68) stay locked: the list then skips them
		for (int s = 0; s < kPartSlotCount; s++) {
			for (int item = kAliasFirst + kAliasCount; item < kCarrierItem; item++) {
				int id = 180 + item;
				InterlockedAnd((volatile LONG*)(game + kUnlockMask[s] + (id >> 5) * 4), ~(LONG)(0x80000000u >> (id & 31)));
			}
		}
		for (const PartPackage& pkg : g_packages) {
			if (pkg.setId.empty()) {
				continue; // a category without sets of our own: its slot only carries other players' sets
			}
			int id = 180 + pkg.item;
			volatile LONG* word = (volatile LONG*)(game + kUnlockMask[pkg.slot] + (id >> 5) * 4);
			LONG bit = (LONG)(0x80000000u >> (id & 31));
			if (!(*word & bit)) {
				InterlockedOr(word, bit);
				set++;
			}
		}
		if (set && !logged) {
			XLS_LOG_INFO("mods: parts: unlocked %d custom part(s) in the profile.", set);
			logged = true;
		}
	}
}

}

void PartsStartUnlocker()
{
	static const uint32_t kGamePtrs[kBuildCount] = {0x18520c0, 0x1842020, 0x18530c0, 0x1842020};
	int build = GameBuild();
	uint32_t gamePtr = build >= 0 ? kGamePtrs[build] : 0;
	if (!gamePtr || PartPackages().empty()) {
		return;
	}
	HANDLE thread = CreateThread(nullptr, 0, UnlockThread, (LPVOID)(uintptr_t)gamePtr, 0, nullptr);
	if (thread) {
		CloseHandle(thread);
	}
}

namespace {

// The colour a part wears for a code's colour byte: that one when the set has it, else its first.
int WornColour(const PartPackage& pkg, uint8_t colour)
{
	for (int c : pkg.colours) {
		if (c == colour) {
			return c;
		}
	}
	return pkg.colours.empty() ? 0 : pkg.colours[0];
}

bool IsCarrier(uint32_t code)
{
	return ((code & 0xff) & 0xdf) == 0x0e && IsCarrierItem((code >> 16) & 0xff);
}

// The set carrier slot `item` wears in category cat (its carrier build), or nullptr.
const PartPackage* CarrierWorn(uint32_t cat, int item)
{
	if (cat >= kPartSlotCount || g_carrierSets[cat].empty()) {
		return nullptr;
	}
	int i = CarrierWornIndex((int)cat, item);
	return &g_carrierSets[cat][i >= 0 && i < (int)g_carrierSets[cat].size() ? i : 0];
}

std::atomic<int> g_lastCarrierCat{0}; // the colour-arrows predicate gets no category
thread_local bool t_inPartStep = false; // the menu's part list: old custom slots stay what they are

// Our generated part a code (set | colour << 8 | variant << 16) names in category cat, or nullptr.
const PartPackage* FindPackage(uint32_t cat, uint32_t code)
{
	if (cat >= kPartSlotCount || ((code & 0xff) & 0xdf) != 0x0e) {
		return nullptr;
	}
	if (IsCarrier(code)) {
		return CarrierWorn(cat, (code >> 16) & 0xff);
	}
	for (const PartPackage& pkg : g_packages) {
		if (pkg.slot == (int)cat && pkg.item == (int)((code >> 16) & 0xff)) {
			return &pkg;
		}
	}
	return nullptr;
}

// --- Per-player carrier sets (sync; notes: lp2-tools/notes/parts-carrier-and-sync-plan.md §6).
// A carrier code only names an alias (faction, loadout), so without more a remote player on our
// alias shows OUR set. Every player publishes their carrier choices as lobby member data "parts"
// (PartsMemberValue); the receiving side keeps them per member and resolves a player slot p
// (game+0x28[p], 0-15) to its member by the XUID in the player's info (offset found at run time
// from our own entry) or, for the test stand-in, by ModCache\parts\fake_member.txt ("slot <p>" then
// a member value, e.g. "1;d.body=spe3"). A match loads every player's parts in one stage loop
// (DX11 7d4260), one archive request per player and category; a player with a set of their own
// gets the archive "CustomParts\<token><set>[<colour>]" (the overlay serves the set's build,
// PartsCarrierRedirect), and their unit's paths (parts+4 = unit, unit parts at unit+0x6f70, player
// slot at parts+0x70) the set's names. The colour travels in the part code itself.
const int kMaxPlayers = 16;
const uint64_t kFakeMember = 0x01100001fffffff0ull; // the fake member's (made up) Steam id

// A member's choices: per alias pair and category, and their last-worn set per category (by id).
struct MemberParts {
	std::map<int, std::string> choice; // ChoiceItem * kPartSlotCount + category -> "<set id>[:<hash>]"
	std::string worn[kPartSlotCount];
	std::map<std::string, int> lore;   // hash -> the part's lore level (";l.<hash>=<level>"; none = 0)
};

std::mutex g_membersMutex;
std::map<uint64_t, MemberParts> g_members; // Steam id -> choices
std::map<uint64_t, std::pair<XUID, std::string>> g_memberValues; // what each member published (kept while "receive" is off)
int g_fakeSlot = -1;                       // the fake member plays this slot
int g_infoXuidOffset = -1;                 // player info -> XUID (found from our own entry)
std::atomic<bool> g_stageSeen{false};      // a stage load has started (PartsPlayer diagnostics)
uint32_t g_unitParts = 0;                  // unit -> its parts object (DX11 0x6f70, DX9 0x6f60); 0 = unknown exe
uint8_t** g_gameObject = nullptr;
using SlotMapFn = int(__attribute__((thiscall)) *)(void*, int);
SlotMapFn g_slotMap = nullptr;             // unit slot >= 100 -> player slot (DX11 7e5d10)
thread_local int t_stagePlayers[kMaxPlayers];
thread_local int t_stagePlayerCount = -1; // inside the stage loop: players present, in request order
thread_local int t_stageRequest = 0;
thread_local const PartPackage* t_requestSet = nullptr; // the request being built wears this set

// Our member value: "1" then ";<item>.<cat>=<set id>:<hash>" per carrier choice and
// ";d.<cat>=<set id>:<hash>" per last-worn set (hash: the set bundle's, MakeBundle), and ";l.<hash>=<level>" per
// part with a lore level (older DLLs skip those entries), so a receiver can filter without downloading.
std::string PartsMemberValue()
{
	std::string value = "1";
	if (!Cfg().partsShare) {
		return value; // "share custom parts" off (Options > Network): no sets, others see stock parts
	}
	std::lock_guard<std::mutex> lock(g_carrierMutex);
	std::map<std::string, int> lore;
	for (int s = 0; s < kPartSlotCount; s++) {
		if (!g_carrierSets[s].empty()) {
			const PartPackage& worn = g_carrierSets[s][g_carrierWorn[s]];
			value += std::string(";d.") + kSlotNames[s] + "=" + worn.setId + ":" + worn.setHash;
			lore[worn.setHash] = worn.lore;
		}
	}
	for (const auto& c : g_carrierChoice) {
		int s = c.first % kPartSlotCount;
		const PartPackage& chosen = g_carrierSets[s][c.second];
		value += ";" + std::to_string(c.first / kPartSlotCount) + "." + kSlotNames[s] + "=" + chosen.setId + ":" + chosen.setHash;
		lore[chosen.setHash] = chosen.lore;
	}
	for (const auto& l : lore) {
		if (l.second > 0) {
			value += ";l." + l.first + "=" + std::to_string(l.second);
		}
	}
	return value;
}

void PublishParts()
{
	xls::MemberDataSet("parts", PartsMemberValue());
}

bool ParseMemberParts(const std::string& value, MemberParts* out)
{
	if (value.compare(0, 1, "1") != 0 || (value.size() > 1 && value[1] != ';')) {
		return false;
	}
	size_t pos = 2;
	while (pos < value.size()) {
		size_t end = value.find(';', pos);
		std::string entry = value.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
		pos = end == std::string::npos ? value.size() : end + 1;
		size_t dot = entry.find('.'), eq = entry.find('=');
		if (dot == std::string::npos || eq == std::string::npos || eq < dot) {
			continue;
		}
		std::string where = entry.substr(0, dot), cat = entry.substr(dot + 1, eq - dot - 1), id = entry.substr(eq + 1);
		if (where == "l") {
			out->lore[cat] = atoi(id.c_str());
			continue;
		}
		for (int s = 0; s < kPartSlotCount; s++) {
			if (_stricmp(cat.c_str(), kSlotNames[s]) != 0) {
				continue;
			}
			if (where == "d") {
				out->worn[s] = id;
			}
			else if (int item = atoi(where.c_str()); IsCarrierItem(item)) {
				out->choice[ChoiceItem(item) * kPartSlotCount + s] = id;
			}
		}
	}
	return true;
}

// --- Other players' sets we don't have: fetched as bundles into ModCache\parts\remote\<hash>\,
// built like ours (own carrier token, internal id "<id>-<hash 8>" so names never meet a local
// set's) and kept apart: worn only by the players who sent them, never in our menu.
std::mutex g_remoteMutex;
std::deque<PartPackage> g_remoteSets[kPartSlotCount]; // deque: pointers stay valid as sets arrive
std::atomic<uint32_t> g_lobbyGen{1};                  // bumped when members' sets or data change: lobby previews reload
std::atomic<uint32_t> g_lobbyForceGen{0};             // a gen whose reload ignores "already wearing it"
std::atomic<DWORD> g_lobbyAgainAt{0};                 // tick of that forced reload (after a set arrived), 0 none
const DWORD kLobbyAgainMs = 2000;
std::map<std::string, int> g_remoteState;             // hash -> 0 fetching, 1 ready, -1 failed
int g_fakeRateKb = 0;                                 // fake_member.txt "rate <KB/s>": its downloads' loopback speed
int g_fakeDelayMs = 0;                                // fake_member.txt "delay <s>": its downloads wait first (a slow connection)
std::vector<PartSet> g_fakeSets;                      // the fake member's library (fake_library\)

const PartPackage* RemoteSet(uint32_t cat, const std::string& hash)
{
	std::lock_guard<std::mutex> lock(g_remoteMutex);
	for (const PartPackage& pkg : g_remoteSets[cat]) {
		if (pkg.setHash == hash) {
			return &pkg;
		}
	}
	return nullptr;
}

// A carrier token for category s no other set (ours or remote) uses, from key.
std::string FreeToken(int s, const std::string& key)
{
	std::set<std::string> used;
	for (const PartPackage& pkg : g_carrierSets[s]) {
		used.insert(pkg.carrierToken);
	}
	for (const PartPackage& pkg : g_remoteSets[s]) {
		used.insert(pkg.carrierToken);
	}
	uint32_t h = Fnv1a32(key.data(), key.size()) % 8000;
	std::string tok;
	do {
		tok = std::string(kPrefixes[s]) + "z" + (char)('g' + h / 400) + (char)('g' + h / 20 % 20) + (char)('g' + h % 20);
		h = (h + 1) % 8000;
	} while (used.count(tok));
	return tok;
}

// The folder a set's lpc.json is in (beside its models; for zips, the unpacked copy).
std::wstring SetFolder(const PartSet& set)
{
	for (const std::wstring& m : set.models) {
		if (!m.empty()) {
			return m.substr(0, m.find_last_of(L"\\/") + 1);
		}
	}
	return std::wstring();
}

// The transport: the bundle with this hash from member, over xls::TransferFetch
// (core/transfer.cpp). The fake member is a loopback peer: its library is served by ServeBundle.
bool FetchBundle(uint64_t member, const std::string& hash, Bytes* bundle)
{
	std::wstring file = Cfg().modCacheDir + L"parts\\remote\\" + Utf8ToWide(hash.c_str()) + L".lpcb";
	bool ok = xls::TransferFetch(member, "part", hash, kMaxBundle, file) && ReadWholeFile(file, bundle);
	DeleteFileW(file.c_str());
	return ok;
}

// What we send others: the bundle of one of our own sets (or the fake member's library), by hash.
std::shared_ptr<xls::TransferSource> ServeBundle(const std::string& hash)
{
	if (hash.empty()) {
		return nullptr;
	}
	std::vector<std::pair<PartSet, std::wstring>> sets; // (set, its folder)
	for (const PartSet& set : PartSets()) {
		if (Cfg().partsShare) {
			sets.emplace_back(set, SetFolder(set));
		}
	}
	for (const PartSet& set : g_fakeSets) {
		sets.emplace_back(set, set.source + L"\\");
	}
	for (const auto& entry : sets) {
		const PartSet& set = entry.first;
		int only = -2; // -1 = the whole set (what older builds ask for), else the part
		for (int s = 0; s < kPartSlotCount; s++) {
			if (set.partHash[s] == hash) {
				only = s;
			}
		}
		if (set.hash == hash) {
			only = -1;
		}
		if (only == -2) {
			continue;
		}
		auto bundle = std::make_shared<Bytes>();
		if (!MakeBundle(entry.second, set, bundle.get(), only) || BundleHash(*bundle) != hash) {
			return nullptr; // changed on disk since it was loaded
		}
		auto source = std::make_shared<xls::TransferSource>();
		source->size = bundle->size();
		source->read = [bundle](uint64_t offset, uint32_t length, uint8_t* out) {
			if (offset + length > bundle->size()) {
				return false;
			}
			memcpy(out, bundle->data() + offset, length);
			return true;
		};
		return source;
	}
	return nullptr;
}

struct RemoteJob {
	uint64_t member;
	std::string hash;
};

// A downloaded set's folder in parts\remote: <Head|Chest|Back|Legs>_<name>_<hash> for a part, Set_<name>_<hash> for a
// whole set (what older builds send), or just <hash> (older builds' cache, and until the download is in).
std::wstring RemotePartDir(const std::string& hash)
{
	std::wstring root = Cfg().modCacheDir + L"parts\\remote\\";
	WIN32_FIND_DATAW fd;
	HANDLE find = FindFirstFileW((root + L"*_" + Utf8ToWide(hash.c_str())).c_str(), &fd);
	if (find != INVALID_HANDLE_VALUE) {
		std::wstring found;
		do {
			if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && CacheNameHash(fd.cFileName) == hash) {
				found = fd.cFileName;
			}
		} while (found.empty() && FindNextFileW(find, &fd));
		FindClose(find);
		if (!found.empty()) {
			return root + found + L"\\";
		}
	}
	return root + Utf8ToWide(hash.c_str()) + L"\\";
}

// A set just downloaded (or found under its hash alone) goes to its named folder, before anything points into it.
std::wstring NameRemotePartDir(const std::string& hash, const std::wstring& dir)
{
	std::wstring root = Cfg().modCacheDir + L"parts\\remote\\";
	if (dir != root + Utf8ToWide(hash.c_str()) + L"\\") {
		return dir; // named already
	}
	std::vector<PartSet> sets;
	LoadFolder(dir, L"remote " + Utf8ToWide(hash.c_str()), &sets);
	if (sets.size() != 1) {
		return dir;
	}
	static const char* const kTypes[kPartSlotCount] = {"Head", "Chest", "Back", "Legs"};
	const char* type = "Set";
	for (int s = 0; s < kPartSlotCount; s++) {
		if (sets[0].partHash[s] == hash && sets[0].hash != hash) {
			type = kTypes[s];
		}
	}
	std::wstring named = root + CacheName(type, sets[0].name, hash);
	if (!MoveFileExW(dir.substr(0, dir.size() - 1).c_str(), named.c_str(), 0)) {
		return dir;
	}
	return named + L"\\";
}

DWORD WINAPI RemoteSetThread(LPVOID param)
{
	MemScope memScope(kMemParts);
	std::unique_ptr<RemoteJob> job((RemoteJob*)param);
	const std::string& hash = job->hash;
	std::wstring dir = RemotePartDir(hash);
	bool ok = GetFileAttributesW((dir + L"verified").c_str()) != INVALID_FILE_ATTRIBUTES;
	if (!ok) {
		if (job->member == kFakeMember && g_fakeDelayMs > 0) {
			XLS_LOG_INFO("mods: parts: fake member's set %s waits %d s (delay).", hash.c_str(), g_fakeDelayMs / 1000);
			Sleep(g_fakeDelayMs);
		}
		DWORD start = GetTickCount();
		Bytes bundle;
		if (!FetchBundle(job->member, hash, &bundle)) {
			XLS_LOG_WARN("mods: parts: could not get set %s from player %llu.", hash.c_str(), (unsigned long long)job->member);
		}
		else if (BundleHash(bundle) != hash) {
			XLS_LOG_WARN("mods: parts: set %s from player %llu doesn't match its hash, dropped.", hash.c_str(), (unsigned long long)job->member);
		}
		else if (!UnpackBundle(bundle, dir)) {
			XLS_LOG_WARN("mods: parts: set %s: bad bundle, dropped.", hash.c_str());
			RemoveTree(dir);
		}
		else {
			WriteWholeFile(dir + L"verified", Bytes());
			ok = true;
			XLS_LOG_INFO("mods: parts: got set %s (%zu bytes) from player %llu in %lu ms.", hash.c_str(), bundle.size(), (unsigned long long)job->member, GetTickCount() - start);
		}
	}
	std::vector<PartSet> sets;
	if (ok) {
		dir = NameRemotePartDir(hash, dir);
		LoadFolder(dir, L"remote " + Utf8ToWide(hash.c_str()), &sets);
	}
	int built = 0;
	bool matches = sets.size() == 1 && sets[0].hash == hash; // a part bundle (or an older build's whole set)
	for (int s = 0; s < kPartSlotCount && sets.size() == 1; s++) {
		matches = matches || sets[0].partHash[s] == hash;
	}
	if (matches) {
		PartSet set = sets[0];
		std::string shown = set.id;
		set.id += "-" + hash.substr(0, 8); // its build folder and model names apart from any local set
		for (int s = 0; s < kPartSlotCount; s++) {
			if (set.models[s].empty()) {
				continue;
			}
			std::string tok;
			{
				std::lock_guard<std::mutex> lock(g_remoteMutex);
				tok = FreeToken(s, hash + ":" + kSlotNames[s]);
			}
			PartPackage pkg;
			if (BuildPackage(set, s, kCarrierItem, &pkg, tok)) {
				pkg.setHash = hash;
				pkg.remote = true;
				std::lock_guard<std::mutex> lock(g_remoteMutex);
				g_remoteSets[s].push_back(pkg);
				built++;
			}
		}
		XLS_LOG_INFO("mods: parts: player set %s (%s) ready, %d part(s); worn from the next load.", shown.c_str(), hash.c_str(), built);
	}
	else if (ok) {
		XLS_LOG_WARN("mods: parts: set %s didn't load (%zu set(s), hash %s).", hash.c_str(), sets.size(), sets.empty() ? "-" : sets[0].hash.c_str());
	}
	{
		std::lock_guard<std::mutex> lock(g_remoteMutex);
		g_remoteState[hash] = built ? 1 : -1;
	}
	if (built) {
		// previews reload now that it's ready (not before: a preview checked while the set was still pending stayed
		// hidden / undressed), and once more, forced, a moment later (see PreviewTick)
		g_lobbyGen++;
		g_lobbyAgainAt = (GetTickCount() + kLobbyAgainMs) | 1;
	}
	return 0;
}

// Starts getting set `hash` from member (once per hash).
void EnsureRemote(uint64_t member, const std::string& hash)
{
	if (!xls::IsContentHash(hash)) {
		XLS_LOG_WARN("mods: parts: player %llu published a malformed set hash, ignored.", (unsigned long long)member);
		return;
	}
	{
		std::lock_guard<std::mutex> lock(g_remoteMutex);
		// a failed fetch is tried again (another member, or the same one once reachable) after 30 s
		static std::map<std::string, DWORD> failedAt;
		auto it = g_remoteState.find(hash);
		if (it != g_remoteState.end() && it->second == -1 && failedAt.emplace(hash, GetTickCount()).first->second + 30000 < GetTickCount()) {
			failedAt.erase(hash);
			g_remoteState.erase(it);
		}
		if (!g_remoteState.emplace(hash, 0).second) {
			return;
		}
	}
	HANDLE thread = CreateThread(nullptr, 0, RemoteSetThread, new RemoteJob{member, hash}, 0, nullptr);
	if (thread) {
		CloseHandle(thread);
	}
}

// What a member's entry "<set id>[:<hash>]" stands for here: our own set when we have that exact
// set (or the id, when the entry has no hash), else the downloaded one; fetches it when missing.
const PartPackage* ResolveEntry(uint64_t member, uint32_t cat, const std::string& entry, bool fetch)
{
	size_t colon = entry.find(':');
	std::string id = entry.substr(0, colon), hash = colon == std::string::npos ? std::string() : entry.substr(colon + 1);
	int i = id.empty() ? -1 : CarrierSetIndex((int)cat, id.c_str());
	if (i >= 0 && (hash.empty() || g_carrierSets[cat][i].setHash == hash)) {
		return &g_carrierSets[cat][i];
	}
	if (hash.empty()) {
		return nullptr;
	}
	for (const PartPackage& pkg : g_carrierSets[cat]) {
		if (pkg.setHash == hash) {
			return &pkg; // the same set under another id
		}
	}
	if (const PartPackage* remote = RemoteSet(cat, hash)) {
		return remote;
	}
	if (fetch) {
		EnsureRemote(member, hash);
	}
	return nullptr;
}

void OnMemberParts(uint64_t steamId, XUID xuid, const std::string& value)
{
	{
		std::lock_guard<std::mutex> lock(g_membersMutex);
		if (value.empty()) {
			g_memberValues.erase(steamId);
		}
		else {
			g_memberValues[steamId] = {xuid, value};
		}
	}
	if (!Cfg().partsReceive && steamId != kFakeMember && !value.empty()) {
		// "receive custom parts" off (Options > Network): as if the member had no parts
		std::lock_guard<std::mutex> lock(g_membersMutex);
		if (g_members.erase(steamId)) {
			g_lobbyGen++;
		}
		return;
	}
	MemberParts parts;
	if (!value.empty() && !ParseMemberParts(value, &parts)) {
		XLS_LOG_WARN("mods: parts: member %llu: unknown parts data \"%.40s\".", (unsigned long long)steamId, value.c_str());
		return;
	}
	// below "receive custom parts"'s lore level: not fetched, blank (a stand-in, not their other sets)
	if (int minimum = Cfg().partsReceiveLore) {
		auto filter = [&](std::string& entry) {
			size_t colon = entry.find(':');
			auto it = colon == std::string::npos ? parts.lore.end() : parts.lore.find(entry.substr(colon + 1));
			if ((it == parts.lore.end() ? 0 : it->second) < minimum) {
				entry.clear();
			}
		};
		for (auto& c : parts.choice) {
			filter(c.second);
		}
		for (std::string& w : parts.worn) {
			filter(w);
		}
	}
	{
		std::lock_guard<std::mutex> lock(g_membersMutex);
		if (value.empty()) {
			g_members.erase(steamId);
			return;
		}
		g_members[steamId] = parts;
	}
	g_lobbyGen++;
	XLS_LOG_INFO("mods: parts: member %llu (xuid 0x%016llx): %zu choice(s): %s", (unsigned long long)steamId, (unsigned long long)xuid, parts.choice.size(), value.c_str());
	// get what we don't have now (in the lobby), not at the match's load
	for (int s = 0; s < kPartSlotCount; s++) {
		ResolveEntry(steamId, s, parts.worn[s], true);
	}
	for (const auto& c : parts.choice) {
		ResolveEntry(steamId, c.first % kPartSlotCount, c.second, true);
	}
}

}

void PartsNetworkChanged()
{
	PublishParts();
	std::map<uint64_t, std::pair<XUID, std::string>> values;
	{
		std::lock_guard<std::mutex> lock(g_membersMutex);
		values = g_memberValues;
	}
	for (const auto& kv : values) {
		OnMemberParts(kv.first, kv.second.first, kv.second.second);
	}
}

namespace {

// The test stand-in for a second client (ModCache\parts\fake_member.txt): "slot <p>" and a parts
// line; without one, it wears every set of ModCache\parts\fake_library\ (set folders this PC
// doesn't have in Parts\, so they come through the download path).
void LoadFakeMember()
{
	Bytes data;
	if (!ReadWholeFile(Cfg().modCacheDir + L"parts\\fake_member.txt", &data)) {
		return;
	}
	std::wstring lib = Cfg().modCacheDir + L"parts\\fake_library\\";
	for (const std::wstring& d : List(lib, true)) {
		size_t before = g_fakeSets.size();
		LoadFolder(lib + d + L"\\", L"fake library " + d, &g_fakeSets);
		if (g_fakeSets.size() > before) {
			g_fakeSets.back().source = lib + d;
		}
	}
	std::string text(data.begin(), data.end());
	int slot = -1;
	std::string value;
	size_t pos = 0;
	while (pos < text.size()) {
		size_t end = text.find('\n', pos);
		std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
		pos = end == std::string::npos ? text.size() : end + 1;
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
			line.pop_back();
		}
		int delay = 0, rate = 0;
		if (sscanf(line.c_str(), "delay %d", &delay) == 1) {
			g_fakeDelayMs = delay * 1000;
			continue;
		}
		if (sscanf(line.c_str(), "rate %d", &rate) == 1) {
			g_fakeRateKb = rate;
			continue;
		}
		if (sscanf(line.c_str(), "slot %d", &slot) == 1 || line.empty() || line[0] == '#') {
			continue;
		}
		value = line;
	}
	if (value.empty() && !g_fakeSets.empty()) {
		value = "1";
		for (const PartSet& set : g_fakeSets) {
			for (int s = 0; s < kPartSlotCount; s++) {
				if (!set.models[s].empty()) {
					value += std::string(";d.") + kSlotNames[s] + "=" + set.id + ":" + set.partHash[s];
				}
			}
		}
	}
	if (slot < 0 || slot >= kMaxPlayers || value.empty()) {
		XLS_LOG_WARN("mods: parts: fake_member.txt needs \"slot <0-15>\" and a parts line (or sets in fake_library).");
		return;
	}
	g_fakeSlot = slot;
	// its sets come over the transfer protocol (loopback), fresh each start
	xls::TransferAddLoopback(kFakeMember, g_fakeRateKb > 0 ? (uint32_t)g_fakeRateKb * 1024 : 0);
	for (const PartSet& set : g_fakeSets) {
		for (int s = 0; s < kPartSlotCount; s++) {
			if (!set.partHash[s].empty()) {
				RemoveTree(RemotePartDir(set.partHash[s]));
			}
		}
	}
	XLS_LOG_INFO("mods: parts: fake member plays slot %d (%zu library set(s), sent over the transfer loopback).", slot, g_fakeSets.size());
	xls::MemberDataInject(kFakeMember, "parts", value);
}

void PartsSyncInit()
{
	xls::TransferRegister("part", ServeBundle);
	xls::MemberDataListen("parts", OnMemberParts);
	xls::ContentAddPending([] {
		std::lock_guard<std::mutex> lock(g_remoteMutex);
		int n = 0;
		for (const auto& kv : g_remoteState) {
			n += kv.second == 0;
		}
		return n;
	});
	PublishParts();
	LoadFakeMember();
}

// The Steam id behind a player info's XUID. The game keeps the OFFLINE xuid (XUserGetSigninInfo
// with XUSER_GET_SIGNIN_INFO_OFFLINE_XUID_ONLY), which we build as the offline flag | Steam account id.
uint64_t InfoSteamId(XUID xuid)
{
	if ((xuid & 0xF000000000000000ull) == XUID_OFFLINE_FLAG && (uint32_t)xuid != 0) {
		return CSteamID((uint32)(xuid & 0xFFFFFFFF), k_EUniversePublic, k_EAccountTypeIndividual).ConvertToUint64();
	}
	return xls::SteamIdFromXuid(xuid).ConvertToUint64();
}

uint64_t MatchSlotMember(int p, const uint8_t* info);

// The member playing slot p, or 0.
uint64_t SlotMember(int p)
{
	if (p == g_fakeSlot) {
		return kFakeMember;
	}
	uint8_t* game = g_gameObject ? *g_gameObject : nullptr;
	uint8_t* info = game && p >= 0 && p < kMaxPlayers ? *(uint8_t**)(game + 0x28 + p * 4) : nullptr;
	if (!info) {
		return 0;
	}
	if (g_infoXuidOffset < 0) {
		// online the infos hold no XUID or name: slot p is the session member table's entry p. Online is the VS
		// flag (+0x256) or a lobby: an online Campaign keeps the flag clear
		return game[0x256] || xls::SessionPresenceLobby().IsValid() ? MatchSlotMember(p, info) : 0;
	}
	uint64_t steamId = InfoSteamId(*(XUID*)(info + g_infoXuidOffset));
	return steamId == xls::SteamLocalId().ConvertToUint64() ? 0 : steamId; // our own: the menu's choice
}

// The set player p wears on carrier alias `item` in category cat, or nullptr (= the alias's own
// choice: our own player, no data, or a set not here (yet)).
const PartPackage* MemberSet(uint64_t member, uint32_t cat, int item);

const PartPackage* PlayerSet(int p, uint32_t cat, int item)
{
	if (p < 0 || p >= kMaxPlayers || cat >= kPartSlotCount) {
		return nullptr;
	}
	return MemberSet(SlotMember(p), cat, item);
}

// The set member wears on carrier alias `item` in category cat, or nullptr (no member / data / set here yet).
const PartPackage* MemberSet(uint64_t member, uint32_t cat, int item)
{
	if (!member || cat >= kPartSlotCount) {
		return nullptr;
	}
	std::string entry;
	{
		std::lock_guard<std::mutex> lock(g_membersMutex);
		auto it = g_members.find(member);
		if (it == g_members.end()) {
			return nullptr;
		}
		auto c = it->second.choice.find(ChoiceItem(item) * kPartSlotCount + (int)cat);
		entry = c != it->second.choice.end() ? c->second : it->second.worn[cat];
	}
	const PartPackage* pkg = entry.empty() ? nullptr : ResolveEntry(member, cat, entry, true);
	if (pkg && pkg->lore < Cfg().partsReceiveLore) {
		pkg = nullptr; // what its own lpc.json says, whatever they published
	}
	if (!pkg && !entry.empty()) {
		static std::set<std::string> missing;
		static std::mutex mutex;
		std::lock_guard<std::mutex> lock(mutex);
		if (missing.insert(entry).second) {
			XLS_LOG_WARN("mods: parts: player %llu wears %s %s, not here (yet) or filtered: shows a stand-in.", (unsigned long long)member, kSlotNames[cat], entry.c_str());
		}
	}
	return pkg;
}

void LogOurIdentity(const char* what, int index, const uint8_t* block, size_t size);

// --- Lobby previews. The lobby screens (DX11 e97b30, ea3e80) give every member a preview
// character (preview+0x212c = its loader character, +0x1ff0 = its parts object, +0x2084 + cat*4 =
// codes, +0x20d4 + cat*4 = load state), dressed once from the session member table (*0x1852850 +
// 0x148 + i*0x7c, 16 entries, +0x64 = present, codes at +0xc + cat*4) by preview apply c3db30
// thiscall(preview, cat, code, 0), with the entry in ebx (e97b30) / edi (ea3e80). We note each
// preview's member, so its carrier parts resolve to that member's sets; when their sets or data
// arrive later, the preview update c3dc00 reloads them (preview set part c3b700 reloads even the same
// code).
// 32-player lobbies would need more than this: the member table, both screens' preview arrays and
// their loops are 16 wide, and the part loader has 32 character slots in all (7d41f0: < 0x20),
// of which the lobby uses 16 (9-24) and the menus a few, so 32 lobby models need the loader's
// character table grown too.
struct LobbyVas {
	uint32_t table, previewApply, previewTick, previewSetPart, previewVisible, setText;
	uint32_t screens[2][3]; // [begin, end) of each lobby screen function, register with the entry (0 ebx, 1 edi)
	int shift;              // the preview's fields sit this far from DX11's (DX9: 0x10 lower)
};
// DX9 by signature (lp2-tools/sigport.py); the member table's layout is the same in both.
const LobbyVas kLobbyVas[kBuildCount] = {
	{0x1852850, 0xc3db30, 0xc3dc00, 0xc3b700, 0xc3a0c0, 0xf4a350, {{0xe97b30, 0xe98c80, 0}, {0xea3e80, 0xea4f10, 1}}, 0},      // DX11
	{0x18427b0, 0xc2df40, 0xc2e010, 0xc2bb10, 0xc2a4d0, 0xf3a620, {{0xe87a60, 0xe88bb0, 0}, {0xe940d0, 0xe95160, 1}}, -0x10}, // DX9
	{0x1853850, 0xc3dba0, 0xc3dc70, 0xc3b770, 0xc3a130, 0xf4a7b0, {{0xe97de0, 0xe98f30, 0}, {0xea4270, 0xea5300, 1}}, 0},      // DX11 1.1
	{0x18427b0, 0xc2da90, 0xc2db60, 0xc2b660, 0xc2a020, 0xf3a6f0, {{0xe87f40, 0xe89090, 0}, {0xe941c0, 0xe95250, 1}}, -0x10}, // DX9 1.1
};
// Screens that show members' characters without one in a register at the preview call: the Campaign lobby
// (DX11 ec03c0: "MsgCampaign", _level0.updateMember; it walks the member table as table + i * 0x7c, names
// at +0x174) and the results screen (DX11 ebd350, the time and members after a mission; entry pointers in a
// local). [begin, end) per build; DX11 1.1 from its call sites (no dump of that exe).
const uint32_t kPreviewScanScreens[kBuildCount][2][2] = {
	{{0xec03c0, 0xec03c0 + 1477}, {0xebd350, 0xebd350 + 2613}}, // DX11
	{{0xeb0590, 0xeb0590 + 1477}, {0xead520, 0xead520 + 2613}}, // DX9
	{{0xec0900, 0xec0980}, {0xebdbc0, 0xebdc10}},               // DX11 1.1
	{{0xeb0650, 0xeb0650 + 1477}, {0xead5b0, 0xead5b0 + 2613}}, // DX9 1.1
};
const uint32_t (*g_previewScan)[2] = nullptr;
const LobbyVas* g_lobbyVas = nullptr;
uintptr_t g_lobbyRebase = 0; // module base - 0x400000
const int kLobbyMembers = 16;
const uint32_t kLobbyEntry = 0x7c;

struct LobbyPreview {
	int member;      // lobby table index
	uint32_t character;
	uint32_t gen;    // g_lobbyGen it was last dressed for
};
std::mutex g_lobbyMutex;
std::map<uint8_t*, LobbyPreview> g_lobbyPreviews;

// What each loader character's carrier part last loaded as (PartRequest): its code and the member's set it
// resolved to (nullptr = our own choice). A preview reloads only the parts that would now load something
// else: asked again for the very file it has, the game's load never finishes (the part stays "loading",
// the preview hidden for good; 2026-10-23, fake member test).
struct LoadedPart {
	uint32_t code;
	const PartPackage* set;
};
std::mutex g_loadedMutex;
std::map<uint32_t, LoadedPart> g_loaded; // character << 8 | cat
int g_lobbyXuidOffset = -1;

using PreviewSetPartFn = void(__attribute__((thiscall)) *)(uint8_t*, uint32_t, uint32_t);
PreviewSetPartFn g_previewSetPart = nullptr;

// The preview's fields (DX11 offsets, moved for the exe).
uint32_t& PvCharacter(uint8_t* preview) { return *(uint32_t*)(preview + 0x212c + g_lobbyVas->shift); }
uint8_t*& PvParts(uint8_t* preview) { return *(uint8_t**)(preview + 0x1ff0 + g_lobbyVas->shift); }
uint32_t& PvCode(uint8_t* preview, uint32_t cat) { return *(uint32_t*)(preview + 0x2084 + g_lobbyVas->shift + cat * 4); }
int32_t& PvState(uint8_t* preview, uint32_t cat) { return *(int32_t*)(preview + 0x20d4 + g_lobbyVas->shift + cat * 4); }

uint8_t* LobbyTable()
{
	return g_lobbyVas ? *(uint8_t**)(g_lobbyRebase + g_lobbyVas->table) : nullptr;
}

uint64_t LobbyMemberId(int i, bool self);

// The Steam id of lobby table entry i (0 = none, or our own: the menu's choice).
uint64_t LobbyMember(int i)
{
	if (i == g_fakeSlot) {
		return kFakeMember;
	}
	return LobbyMemberId(i, false);
}

// The Steam id of lobby table entry i (0 = none; ours only when self). The entries hold no XUID
// or account id, only the gamertag (+0x2c, 16 bytes): matched against the Steam lobby's members'
// gamertags (refreshed once a second).
uint64_t LobbyMemberId(int i, bool self)
{
	uint8_t* table = LobbyTable();
	if (!table || i < 0 || i >= kLobbyMembers || table[0x148 + i * kLobbyEntry + 0x64] != 1 || !xls::SteamReady()) {
		return 0;
	}
	std::string name((const char*)table + 0x148 + i * kLobbyEntry + 0x2c, strnlen((const char*)table + 0x148 + i * kLobbyEntry + 0x2c, 16));
	static std::mutex mutex;
	static std::map<std::string, uint64_t> byName;
	static DWORD built = 0;
	CSteamID lobby = xls::SessionPresenceLobby(); // before our lock
	std::lock_guard<std::mutex> lock(mutex);
	if (!built || GetTickCount() - built > 1000) {
		built = GetTickCount() | 1;
		byName.clear();
		ISteamMatchmaking* mm = xls::SteamMatchmaking();
		int count = lobby.IsValid() && mm ? mm->GetNumLobbyMembers(lobby) : 0;
		for (int m = 0; m < count; m++) {
			CSteamID member = xls::LobbyMember(mm, lobby, m);
			std::string tag = xls::GamertagForSteamId(member);
			byName[tag.substr(0, 15)] = member.ConvertToUint64(); // the game keeps 15 characters
			byName[tag.substr(0, 16)] = member.ConvertToUint64();
		}
		if (!lobby.IsValid() || !count) {
			byName[xls::GamertagForSteamId(xls::SteamLocalId()).substr(0, 15)] = xls::SteamLocalId().ConvertToUint64();
		}
	}
	auto it = byName.find(name);
	if (it == byName.end()) {
		static std::set<std::string> missing;
		if (missing.insert(name).second) {
			XLS_LOG_WARN("mods: parts: lobby entry %d \"%s\" matches no lobby member's gamertag.", i, name.c_str());
		}
		return 0;
	}
	static std::set<uint64_t> logged;
	if (logged.insert(it->second).second) {
		XLS_LOG_INFO("mods: parts: lobby entry %d \"%s\" is %llu.", i, name.c_str(), (unsigned long long)it->second);
	}
	return !self && it->second == xls::SteamLocalId().ConvertToUint64() ? 0 : it->second;
}

// The member playing match slot p (online), or 0 (none / our own). The game numbers players by their
// session member table entry (sGameNetwork's own number, FUN_008029c0, indexes that table in match
// code too), so slot p is entry p; the part codes the slot loads (info+0xb4) must match that entry's
// (+0xc). If they don't, the one entry with the slot's codes is taken; failing that, entry p.
uint64_t MatchSlotMember(int p, const uint8_t* info)
{
	uint8_t* table = LobbyTable();
	if (!table || p < 0 || p >= kLobbyMembers) {
		return 0;
	}
	auto present = [&](int i) { return table[0x148 + i * kLobbyEntry + 0x64] == 1; };
	auto same = [&](int i) { return memcmp(table + 0x148 + i * kLobbyEntry + 0xc, info + 0xb4, 4 * 4) == 0; };
	int entry = -1;
	const char* how = "";
	if (present(p) && same(p)) {
		entry = p, how = "same entry, codes match";
	}
	else {
		int found = -1, count = 0;
		for (int i = 0; i < kLobbyMembers; i++) {
			if (present(i) && same(i)) {
				found = i, count++;
			}
		}
		if (count == 1) {
			entry = found, how = "codes match only this entry";
		}
		else if (present(p)) {
			entry = p, how = count ? "same entry, codes shared by several" : "same entry, codes differ";
		}
	}
	uint64_t member = entry >= 0 ? LobbyMemberId(entry, true) : 0;
	static std::mutex mutex;
	static std::map<int, std::pair<int, uint64_t>> logged;
	{
		std::lock_guard<std::mutex> lock(mutex);
		auto& last = logged[p];
		if (last.first != entry + 1 || last.second != member) {
			last = {entry + 1, member};
			XLS_LOG_INFO("mods: parts: match slot %d -> member table entry %d (%s) -> %llu%s.", p, entry, entry >= 0 ? how : "no entry",
				(unsigned long long)member, member == xls::SteamLocalId().ConvertToUint64() ? " (us)" : "");
		}
	}
	if (entry == g_fakeSlot && entry >= 0) {
		return kFakeMember;
	}
	return member == xls::SteamLocalId().ConvertToUint64() ? 0 : member;
}

uint64_t LobbyMemberIdByXuid(int i, bool self)
{
	uint8_t* table = LobbyTable();
	if (!table || i < 0 || i >= kLobbyMembers || table[0x148 + i * kLobbyEntry + 0x64] != 1 || !xls::SteamReady()) {
		return 0;
	}
	if (g_lobbyXuidOffset < 0) {
		// where an entry keeps the XUID: ours, in our own entry
		static bool reported = false;
		XUID ours = xls::XuidFromSteamId(xls::SteamLocalId());
		XUID oursOffline = XUID_OFFLINE_FLAG | (ours & 0xFFFFFFFF);
		for (int j = 0; j < kLobbyMembers && g_lobbyXuidOffset < 0; j++) {
			uint8_t* entry = table + 0x148 + j * kLobbyEntry;
			for (int o = 0; entry[0x64] == 1 && o + 8 <= (int)kLobbyEntry; o += 4) {
				XUID x = *(XUID*)(entry + o);
				if (x == ours || x == oursOffline) {
					g_lobbyXuidOffset = o;
					XLS_LOG_INFO("mods: parts: lobby members keep the XUID at +0x%x.", o);
					break;
				}
			}
		}
		if (g_lobbyXuidOffset < 0) {
			if (!reported) {
				reported = true;
				XLS_LOG_WARN("mods: parts: our XUID is not in the lobby member table; lobby previews show our choices.");
				for (int j = 0; j < kLobbyMembers; j++) {
					if (table[0x148 + j * kLobbyEntry + 0x64] == 1) {
						LogOurIdentity("lobby entry", j, table + 0x148 + j * kLobbyEntry, kLobbyEntry);
					}
				}
			}
			return 0;
		}
	}
	uint64_t id = InfoSteamId(*(XUID*)(table + 0x148 + i * kLobbyEntry + g_lobbyXuidOffset));
	return !self && id == xls::SteamLocalId().ConvertToUint64() ? 0 : id;
}

// Only while we're in a lobby: previews met earlier are gone (their memory may be another's now).
bool LobbyPreviewsLive()
{
	if (!g_lobbyVas) {
		return false;
	}
	if (!xls::SessionPresenceLobby().IsValid()) { // before our lock (the session code calls in under its own)
		std::lock_guard<std::mutex> lock(g_lobbyMutex);
		g_lobbyPreviews.clear();
		return false;
	}
	return true;
}

// The lobby member a preview's loader character / parts object is dressed for, or -1.
int LobbyMemberOfCharacter(uint32_t character)
{
	if (!LobbyPreviewsLive()) {
		return -1;
	}
	std::lock_guard<std::mutex> lock(g_lobbyMutex);
	for (const auto& lp : g_lobbyPreviews) {
		if (lp.second.character == character && PvCharacter(lp.first) == character) {
			return lp.second.member;
		}
	}
	return -1;
}

int LobbyMemberOfParts(uint8_t* parts)
{
	if (!LobbyPreviewsLive()) {
		return -1;
	}
	std::lock_guard<std::mutex> lock(g_lobbyMutex);
	for (const auto& lp : g_lobbyPreviews) {
		if (PvParts(lp.first) == parts) {
			return lp.second.member;
		}
	}
	return -1;
}

// Whether member's part in category cat (alias item) is theirs and still on its way (asked for or
// downloading), as opposed to here, failed (shown as our choice), or not theirs.
bool MemberPartPending(uint64_t member, uint32_t cat, int item)
{
	if (!member || cat >= kPartSlotCount || MemberSet(member, cat, item)) {
		return false;
	}
	std::string entry;
	{
		std::lock_guard<std::mutex> lock(g_membersMutex);
		auto it = g_members.find(member);
		if (it == g_members.end()) {
			return false;
		}
		auto c = it->second.choice.find(ChoiceItem(item) * kPartSlotCount + (int)cat);
		entry = c != it->second.choice.end() ? c->second : it->second.worn[cat];
	}
	size_t colon = entry.find(':');
	if (colon == std::string::npos) {
		return false;
	}
	std::lock_guard<std::mutex> lock(g_remoteMutex);
	auto it = g_remoteState.find(entry.substr(colon + 1));
	return it == g_remoteState.end() || it->second == 0;
}

// Preview visible check c3a0c0 fastcall(preview) (its result gates the whole draw; the game already
// hides a preview while its parts load): a lobby preview stays hidden while its member's parts are
// still downloading, and shows once they're here (the update then reloads it, see PreviewTick).
using PreviewVisibleFn = uint32_t(__attribute__((fastcall)) *)(uint8_t*);
PreviewVisibleFn g_previewVisibleOriginal = nullptr;

uint32_t __attribute__((fastcall)) PreviewVisible(uint8_t* preview)
{
	uint32_t visible = g_previewVisibleOriginal(preview);
	if (!(visible & 0xff)) {
		return visible;
	}
	int member;
	{
		std::lock_guard<std::mutex> lock(g_lobbyMutex);
		auto it = g_lobbyPreviews.find(preview);
		if (it == g_lobbyPreviews.end()) {
			return visible;
		}
		member = it->second.member;
	}
	if (!LobbyPreviewsLive()) {
		return visible;
	}
	uint64_t id = LobbyMember(member);
	bool waiting = false;
	for (uint32_t cat = 0; cat < kPartSlotCount && !waiting; cat++) {
		uint32_t code = PvCode(preview, cat);
		waiting = IsCarrier(code) && MemberPartPending(id, cat, (code >> 16) & 0xff);
	}
	static std::mutex mutex;
	static std::map<uint8_t*, bool> shown; // preview -> hidden, for the log
	{
		std::lock_guard<std::mutex> lock(mutex);
		bool& was = shown[preview];
		if (was != waiting) {
			was = waiting;
			XLS_LOG_INFO("mods: parts: lobby member %d %s.", member, waiting ? "hidden while their parts download" : "shown");
		}
	}
	return waiting ? visible & ~0xffu : visible;
}

// Flash text set f4a350 thiscall(screen, field, text): the lobby screens set each member's name
// from their table entry (+0x2c), every frame; a member downloading content gets
// "<name> [DL 1/3 45%]" (ours from our own batch, the others' from what they publish), one with
// everything "<name> [READY]" (players without the mod loader publish nothing: no tag). The fake
// member stands in for its slot.
using SetTextFn = void(__attribute__((thiscall)) *)(uint8_t*, int, const char*);
SetTextFn g_setTextOriginal = nullptr;

void __attribute__((thiscall)) SetText(uint8_t* screen, int field, const char* text)
{
	uint8_t* table = LobbyTable();
	uint32_t va = (uint32_t)((uintptr_t)__builtin_return_address(0) - g_lobbyRebase);
	bool lobbyScreen = false;
	for (const auto& range : g_lobbyVas->screens) {
		lobbyScreen = lobbyScreen || (va >= range[0] && va < range[1]);
	}
	lobbyScreen = lobbyScreen || (g_previewScan && va >= g_previewScan[0][0] && va < g_previewScan[0][1]); // the Campaign lobby
	intptr_t at = table && text ? (const uint8_t*)text - (table + 0x148 + 0x2c) : -1;
	if (!lobbyScreen || at < 0 || at >= kLobbyMembers * (intptr_t)kLobbyEntry || at % kLobbyEntry) {
		g_setTextOriginal(screen, field, text);
		return;
	}
	int i = (int)(at / kLobbyEntry);
	{
		// how often the list sets names (once per change, or every frame), for the notes
		static DWORD first = GetTickCount();
		static int calls = 0;
		static bool reported = false;
		if (!reported && ++calls && GetTickCount() - first > 5000) {
			reported = true;
			XLS_LOG_INFO("mods: parts: lobby names set %d time(s) in 5 s.", calls);
		}
	}
	int file, files, percent;
	uint64_t id = i == g_fakeSlot ? kFakeMember : LobbyMemberId(i, true);
	// ours (and the fake member's, which publishes nothing: its downloads are ours) from our batch
	bool local = id == kFakeMember || (id && id == xls::SteamLocalId().ConvertToUint64());
	bool downloading = local ? xls::ContentLocalProgress(&file, &files, &percent) : id && xls::ContentMemberProgress(id, &file, &files, &percent);
	bool ready = !downloading && (local || (id && xls::ContentMemberReady(id)));
	if (!downloading && !ready) {
		g_setTextOriginal(screen, field, text);
		return;
	}
	thread_local char shown[96];
	if (downloading) {
		snprintf(shown, sizeof(shown), "%.16s [DL %d/%d %d%%]", text, file, files, percent);
	}
	else {
		snprintf(shown, sizeof(shown), "%.16s [READY]", text);
	}
	g_setTextOriginal(screen, field, shown);
}

// Preview apply c3db30, before the game: from a lobby screen, which member the preview is for.
// The member table entry a value points at (the entry, or table + i * 0x7c as the Campaign lobby walks it), or -1.
int EntryOf(uint8_t* table, uintptr_t v)
{
	for (intptr_t base : {(intptr_t)0x148, (intptr_t)0}) {
		intptr_t at = (intptr_t)v - (intptr_t)(table + base);
		if (at >= 0 && at < kLobbyMembers * (intptr_t)kLobbyEntry && at % kLobbyEntry == 0 && table[0x148 + at + 0x64] == 1) {
			return (int)(at / kLobbyEntry);
		}
	}
	return -1;
}

// regs: the pushal block at the call (edi, esi, ebp, esp, ebx, edx, ecx, eax), then the return address and the
// caller's frame.
extern "C" __attribute__((used)) void __stdcall PreviewApplied(uint8_t* preview, uint8_t* ebx, uint8_t* edi, uintptr_t ret, const uintptr_t* regs)
{
	uint8_t* table = LobbyTable();
	if (!table || !preview) {
		return;
	}
	uint32_t va = (uint32_t)(ret - g_lobbyRebase);
	int scanned = -1;
	const char* found = "";
	for (int k = 0; g_previewScan && k < 2 && scanned < 0; k++) {
		if (va < g_previewScan[k][0] || va >= g_previewScan[k][1]) {
			continue;
		}
		const int order[] = {0, 1, 2, 4, 5, 6, 7}; // the registers, then the frame
		for (int r : order) {
			if ((scanned = EntryOf(table, regs[r])) >= 0) {
				found = "register";
				break;
			}
		}
		for (int w = 0; scanned < 0 && w < 0xc0; w++) {
			MEMORY_BASIC_INFORMATION mbi;
			const uintptr_t* at = regs + 9 + w;
			if (w % 256 == 0 && (!VirtualQuery(at, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)) {
				break;
			}
			if ((scanned = EntryOf(table, *at)) >= 0) {
				found = "frame";
			}
		}
		if (scanned < 0) {
			static int misses = 0;
			if (misses++ < 8) {
				XLS_LOG_INFO("mods: parts: %s preview 0x%p: no member entry found at the call (0x%08x).", k ? "results" : "campaign lobby", preview, va);
			}
			return;
		}
	}
	const uint32_t none[3] = {0, 0, 0};
	auto screens = g_lobbyVas->screens;
	for (int k = -1; k < 2; k++) {
		const uint32_t* screen = k < 0 ? none : screens[k];
		if (k < 0 ? scanned < 0 : va < screen[0] || va >= screen[1]) {
			continue;
		}
		int member = scanned;
		if (k >= 0) {
			intptr_t at = (screen[2] ? edi : ebx) - (table + 0x148);
			if (at < 0 || at >= kLobbyMembers * (intptr_t)kLobbyEntry || at % kLobbyEntry) {
				return;
			}
			member = (int)(at / kLobbyEntry);
		}
		uint32_t character = PvCharacter(preview);
		std::lock_guard<std::mutex> lock(g_lobbyMutex);
		auto it = g_lobbyPreviews.find(preview);
		if (it != g_lobbyPreviews.end() && it->second.member == member && it->second.character == character) {
			return;
		}
		XLS_LOG_INFO("mods: parts: lobby preview 0x%p (character %u) shows member %d%s%s.", preview, character, member, *found ? ", found in the " : "", found);
		static bool probed = false;
		if (!probed) {
			probed = true;
			LobbyMemberId(member, true); // finds (and logs) where entries keep the XUID
		}
		// gen 0: the next update reloads its carrier parts, so what it loaded (and the game may not
		// load again for the same code) matches the paths that now resolve to this member's sets
		g_lobbyPreviews[preview] = LobbyPreview{member, character, 0};
		return;
	}
}

// Preview update c3dc00, every frame: a lobby preview whose member's sets or data changed since it
// was dressed reloads its carrier parts (once none is mid-load).
extern "C" __attribute__((used)) void __stdcall PreviewTick(uint8_t* preview)
{
	// A set that arrived fast could be taken up by a preview mid-load and still show it invisible (the part's load
	// started before the archives were there): a second, forced reload a moment after each arrival.
	DWORD again = g_lobbyAgainAt;
	if (again && (int32_t)(GetTickCount() - again) >= 0 && g_lobbyAgainAt.compare_exchange_strong(again, 0)) {
		g_lobbyForceGen = ++g_lobbyGen;
	}
	uint32_t gen = g_lobbyGen;
	int member;
	{
		std::lock_guard<std::mutex> lock(g_lobbyMutex);
		auto it = g_lobbyPreviews.find(preview);
		if (it == g_lobbyPreviews.end() || it->second.gen == gen) {
			return;
		}
		for (uint32_t cat = 0; cat < kPartSlotCount; cat++) {
			int32_t state = PvState(preview, cat);
			if (IsCarrier(PvCode(preview, cat)) && (state == 1 || state == 4)) {
				// loading: next frame (logged once per state change, to see a part that never finishes)
				static std::map<uint8_t*, std::string> waited;
				char now[64];
				snprintf(now, sizeof(now), "%d %d %d %d", PvState(preview, 0), PvState(preview, 1), PvState(preview, 2), PvState(preview, 3));
				if (waited[preview] != now) {
					waited[preview] = now;
					XLS_LOG_INFO("mods: parts: lobby preview 0x%p waits for gen %u: part states %s.", preview, gen, now);
				}
				return;
			}
		}
		it->second.gen = gen;
		member = it->second.member;
	}
	uint64_t id = LobbyMember(member);
	uint32_t character = PvCharacter(preview);
	std::string reloaded;
	for (uint32_t cat = 0; cat < kPartSlotCount; cat++) {
		uint32_t code = PvCode(preview, cat);
		if (!IsCarrier(code)) {
			continue;
		}
		const PartPackage* want = MemberSet(id, cat, (code >> 16) & 0xff);
		{
			std::lock_guard<std::mutex> lock(g_loadedMutex);
			auto was = g_loaded.find(character << 8 | cat);
			if (gen != g_lobbyForceGen && was != g_loaded.end() && was->second.code == code && was->second.set == want) {
				continue; // already wearing it
			}
		}
		g_previewSetPart(preview, cat, code);
		reloaded += std::string(reloaded.empty() ? "" : ", ") + kSlotNames[cat];
	}
	if (!reloaded.empty()) {
		XLS_LOG_INFO("mods: parts: lobby preview 0x%p (member %d) reloads %s for gen %u.", preview, member, reloaded.c_str(), gen);
	}
}

extern "C" void* g_previewApplyTramp;
extern "C" void* g_previewTickTramp;
__attribute__((used)) void* g_previewApplyTramp = nullptr;
__attribute__((used)) void* g_previewTickTramp = nullptr;
extern "C" void PreviewApplyStub();
extern "C" void PreviewTickStub();
asm(".text\n"
    "_PreviewApplyStub:\n"
    "  pushal\n"
    "  push %esp\n"      // the pushal block (registers, then the return address and the caller's frame)
    "  pushl 36(%esp)\n" // the return address
    "  push %edi\n"
    "  push %ebx\n"
    "  push %ecx\n"
    "  call _PreviewApplied@20\n"
    "  popal\n"
    "  jmp *_g_previewApplyTramp\n"
    "_PreviewTickStub:\n"
    "  pushal\n"
    "  push %ecx\n"
    "  call _PreviewTick@4\n"
    "  popal\n"
    "  jmp *_g_previewTickTramp\n");

// Diagnostics for slot -> player: where our account id (the low dword of every XUID form and Steam
// id) and our gamertag sit in a block (a lobby entry, a player info).
void LogOurIdentity(const char* what, int index, const uint8_t* block, size_t size)
{
	uint32_t account = (uint32_t)xls::SteamLocalId().GetAccountID();
	std::string tag = xls::GamertagForSteamId(xls::SteamLocalId());
	std::string hits;
	for (size_t o = 0; o + 4 <= size; o++) {
		if (*(const uint32_t*)(block + o) == account) {
			hits += FormatA(" id@+0x%x(%016llx)", (unsigned)o, o >= 4 ? (unsigned long long)*(const uint64_t*)(block + o - 4) : 0ull);
		}
		if (!tag.empty() && o + tag.size() <= size && memcmp(block + o, tag.data(), tag.size()) == 0) {
			hits += FormatA(" name@+0x%x", (unsigned)o);
		}
	}
	XLS_LOG_INFO("mods: parts: %s %d: our account %08x / \"%s\":%s", what, index, account, tag.c_str(), hits.empty() ? " not here" : hits.c_str());
}

// Finds where a player info keeps the XUID: our own XUID in our own entry (once).
void FindInfoXuid(uint8_t* game)
{
	if (g_infoXuidOffset >= 0 || !xls::SteamReady()) {
		return;
	}
	XUID ours = xls::XuidFromSteamId(xls::SteamLocalId());
	XUID oursOffline = XUID_OFFLINE_FLAG | (ours & 0xFFFFFFFF); // what the game keeps (xuser.cpp)
	for (int p = 0; p < kMaxPlayers; p++) {
		uint8_t* info = *(uint8_t**)(game + 0x28 + p * 4);
		MEMORY_BASIC_INFORMATION mbi;
		if (!info || !VirtualQuery(info, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
			continue;
		}
		size_t room = (uint8_t*)mbi.BaseAddress + mbi.RegionSize - info;
		for (size_t o = 0; o + 8 <= 0x900 && o + 8 <= room; o += 4) { // infos are 0x900 apart
			XUID x = *(XUID*)(info + o);
			if (x == ours || x == oursOffline) {
				g_infoXuidOffset = (int)o;
				XLS_LOG_INFO("mods: parts: player %d's info holds our %s xuid at +0x%x.", p, x == ours ? "online" : "offline", (unsigned)o);
				return;
			}
		}
	}
	static bool logged = false;
	if (!logged) {
		logged = true;
		XLS_LOG_WARN("mods: parts: our xuid 0x%016llx not found in the player infos, online or offline (online slots map through the member table).", (unsigned long long)ours);
		for (int p = 0; p < kMaxPlayers; p++) {
			uint8_t* info = *(uint8_t**)(game + 0x28 + p * 4);
			MEMORY_BASIC_INFORMATION mbi;
			if (info && VirtualQuery(info, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
			    (size_t)((uint8_t*)mbi.BaseAddress + mbi.RegionSize - info) >= 0x900 && (info[8] & 1)) {
				LogOurIdentity("player info", p, info, 0x900);
			}
		}
	}
}

// The player whose controller drives unit, or -1: the game's own lookup (DX11 f87f40) walks the
// player infos (game+0x28[p]) -> +0x480 -> +0x40 = that player's unit. Works for every unit class
// (match units embed their parts at +0x2700, not at the +0x6f70 of the 8cc550 class).
int OwnerPlayer(uint8_t* owner)
{
	uint8_t* game = g_gameObject ? *g_gameObject : nullptr;
	auto live = [](uint8_t* o) { return (uintptr_t)o >= 0x10000 && ((*(uint32_t*)(o + 4) & 7) == 1 || (*(uint32_t*)(o + 4) & 7) == 2); };
	if (!game || !live(owner)) {
		return -1;
	}
	for (int p = 0; p < kMaxPlayers; p++) {
		uint8_t* info = *(uint8_t**)(game + 0x28 + p * 4);
		if (!info || !(info[8] & 1)) {
			continue;
		}
		uint8_t* x = *(uint8_t**)(info + 0x480);
		if (live(x) && *(uint8_t**)(x + 0x40) == owner) {
			return p;
		}
	}
	return -1;
}

// The player slot of the unit a parts object belongs to, or -1 (menu previews, unknown exe).
int PartsPlayer(uint8_t* parts)
{
	if (!g_unitParts) {
		return -1;
	}
	uint8_t* owner = *(uint8_t**)(parts + 4);
	if (!owner || owner + g_unitParts != parts) {
		int player = g_stageSeen ? OwnerPlayer(owner) : -1;
		static std::mutex mutex;
		static std::set<uint64_t> seen;
		if (g_stageSeen) {
			std::lock_guard<std::mutex> lock(mutex);
			if (seen.size() < 32 && seen.insert((uint64_t)(uintptr_t)owner << 8 | (uint8_t)player).second) {
				XLS_LOG_INFO("mods: parts: owner 0x%p (parts at +0x%x) -> player %d.", owner, (unsigned)(parts - owner), player);
			}
		}
		return player;
	}
	int raw = *(int*)(parts + 0x70);
	int player = raw;
	if (raw >= 100) {
		uint8_t* game = g_gameObject ? *g_gameObject : nullptr;
		player = game && g_slotMap ? g_slotMap(game, raw - 100) : -1;
	}
	static std::atomic<int> logged{0};
	if (logged++ < 32) {
		XLS_LOG_INFO("mods: parts: unit 0x%p slot %d -> player %d.", owner, raw, player);
	}
	return player >= 0 && player < kMaxPlayers ? player : -1;
}

using PartCodeFn = uint32_t(__cdecl*)(uint32_t, uint32_t);
PartCodeFn g_partCodeOriginal = nullptr;

// --- Stand-ins. A carrier code on another player whose part we can't show (receiving off, below the lore level, they
// don't share, the download failed or is still running) shows a stock outfit of their faction instead of our own set:
// picked by their Steam id and the lobby's, in colour A. Outfits are the game's id tables' parts that exist in all four
// categories under one set and variant. Their archives and paths always use the |0x20 form of the set byte (bd260000).
const std::vector<uint32_t>& StockSets(int faction)
{
	static std::vector<uint32_t> sets[5];
	static std::once_flag once;
	std::call_once(once, [] {
		std::set<uint32_t> have[kPartSlotCount];
		for (int s = 0; s < kPartSlotCount; s++) {
			for (uint32_t id = 1; id < 180; id++) {
				uint32_t code = g_partCodeOriginal(id, s), set = code & 0xdf;
				if (code && !(code & 0xff00) && (set < 0x0c || set > 0x0f)) {
					have[s].insert(code);
				}
			}
		}
		for (uint32_t code : have[0]) {
			if (have[1].count(code) && have[2].count(code) && have[3].count(code) && code >> 24 < 5) {
				sets[code >> 24].push_back(code | 0x20);
			}
		}
	});
	return sets[faction];
}

// The code member shows instead of carrier code `code`, or 0 (our own player, or their part is here).
uint32_t StandInCode(uint64_t member, uint32_t cat, uint32_t code)
{
	if (!member || cat >= kPartSlotCount || !g_partCodeOriginal || !IsCarrier(code)) {
		return 0;
	}
	int item = (code >> 16) & 0xff;
	if (MemberSet(member, cat, item)) {
		return 0;
	}
	const std::vector<uint32_t>& sets = StockSets(item >= kAliasFirst && item < kAliasFirst + kAliasCount ? (item - kAliasFirst) / 4 : 0);
	if (sets.empty()) {
		return 0;
	}
	static std::atomic<uint64_t> lastLobby{0}; // the lobby may be gone by the time a match's paths are built
	if (CSteamID lobby = xls::SessionPresenceLobby(); lobby.IsValid()) {
		lastLobby = lobby.ConvertToUint64();
	}
	uint64_t hash = 0xcbf29ce484222325ull;
	for (uint64_t v : {member, lastLobby.load()}) {
		for (int i = 0; i < 8; i++) {
			hash = (hash ^ ((v >> (i * 8)) & 0xff)) * 0x100000001b3ull;
		}
	}
	return sets[hash % sets.size()];
}

// The set the carrier part a parts object wears in category cat (alias item) stands for.
const PartPackage* CarrierFor(uint8_t* parts, uint32_t cat, int item)
{
	int member = LobbyMemberOfParts(parts);
	if (const PartPackage* own = member >= 0 ? MemberSet(LobbyMember(member), cat, item) : PlayerSet(PartsPlayer(parts), cat, item)) {
		return own;
	}
	return CarrierWorn(cat, item);
}

// --- Path hook: after the game builds a part's resource path (thiscall(parts, out, kind, cat)),
// a category wearing one of our generated DLC slots gets its model (kind 0) and colour texture
// (kind 1) from the lpc copy in the slot archives. parts+0x44+cat*4: set byte (DLC = 0x0e / 0x2e), +0x46: variant
// (the DLC slot). Category order hd, bd, bk, lg = PartSlot.
using PathFn = void(__attribute__((thiscall)) *)(uint8_t*, char*, int, uint32_t);
PathFn g_pathOriginal = nullptr;

void __attribute__((thiscall)) PartPath(uint8_t* parts, char* out, int kind, uint32_t cat)
{
	if (cat < kPartSlotCount && IsCarrier(*(uint32_t*)(parts + 0x44 + cat * 4))) {
		uint32_t* worn = (uint32_t*)(parts + 0x44 + cat * 4);
		int lobby = LobbyMemberOfParts(parts), player = lobby >= 0 ? -1 : PartsPlayer(parts);
		uint64_t member = lobby >= 0 ? LobbyMember(lobby) : player >= 0 ? SlotMember(player) : 0;
		if (uint32_t stock = StandInCode(member, cat, *worn)) {
			uint32_t code = *worn;
			*worn = stock;
			g_pathOriginal(parts, out, kind, cat);
			*worn = code;
			return;
		}
	}
	g_pathOriginal(parts, out, kind, cat);
	if (cat >= 4 || kind < 0 || kind > 5 || kind == 2) {
		return;
	}
	uint8_t set = parts[0x44 + cat * 4];
	uint8_t variant = parts[0x46 + cat * 4];
	if (kind >= 3) {
		// effect provider (3) and the other models (4, 5): the worn set's own names
		if ((set & 0xdf) == 0x0e && IsCarrierItem(variant)) {
			if (const PartPackage* worn = CarrierFor(parts, cat, variant); worn && worn->carrierToken.size() == 6) {
				std::string path = out;
				for (const char* mid : {"0e", "2e", "f6"}) {
					ReplaceAll(&path, std::string(kPrefixes[cat]) + mid + Hex2(variant), worn->carrierToken);
				}
				memcpy(out, path.c_str(), path.size() + 1); // same length
			}
		}
		return;
	}
	if ((set & 0xdf) != 0x0e) {
		return;
	}
	const PartPackage* found = IsCarrier(set | (uint32_t)variant << 16) ? CarrierFor(parts, cat, variant) : FindPackage(cat, set | (uint32_t)variant << 16);
	if (found) {
		const PartPackage& pkg = *found;
		if (!pkg.lpcPath.empty()) {
			char letter = (char)('A' + WornColour(pkg, parts[0x45 + cat * 4]));
			static uint8_t seen[kPartSlotCount] = {0xff, 0xff, 0xff, 0xff};
			if (kind == 1 && seen[cat] != parts[0x45 + cat * 4]) {
				seen[cat] = parts[0x45 + cat * 4];
				XLS_LOG_INFO("mods: parts: %s %s colour byte %u -> %c.", pkg.setId.c_str(), kSlotNames[cat], seen[cat], letter);
			}
			std::string path = pkg.lpcPath + (kind == 1 ? std::string("_BM-00_") + letter : "");
			if (kind == 0 && (pkg.modelVariants >> (letter - 'A') & 1)) {
				path += std::string("_") + letter; // this colour's model copy (material overrides)
			}
			if (path.size() < 64) {
				memcpy(out, path.c_str(), path.size() + 1);
			}
		}
	}
}

// --- Customise menu colours (DX11; notes: lp2-tools/notes/parts-menu.md). The game won't step a
// DLC part's colour and shows its swatch as "" ("LOST PLANET 2"). For our parts with more than
// one colour: the colour step moves through the set's colours, and the swatch shows the letter.
// Colour step FUN_00eeb9a0 thiscall(menu, cat, code, dir): after its DLC / single-colour checks
// (0xeeb9d4) it adds dir to menu+0x54+cat (wrap 0-3), stores it in the codes, reloads the preview,
// sets the swatch and plays the sound; we enter there with the colour primed to land on ours.
using ColourStepFn = void(__attribute__((thiscall)) *)(uint8_t*, uint32_t, uint32_t, int);
using SwatchFn = void(__attribute__((thiscall)) *)(uint8_t*, uint32_t, uint32_t, uint32_t);
ColourStepFn g_colourStepOriginal = nullptr;
ColourStepFn g_colourStepTail = nullptr;
SwatchFn g_swatchOriginal = nullptr;

void SetChosenColour(const PartPackage& pkg, uint32_t code, int colour);

uint32_t MenuCode(uint8_t* menu, uint32_t cat)
{
	return *(uint32_t*)(menu + 0xa8 + (cat + *(int32_t*)(menu + 0xa4) * 8) * 4);
}

void __attribute__((thiscall)) ColourStep(uint8_t* menu, uint32_t cat, uint32_t code, int dir)
{
	const PartPackage* pkg = FindPackage(cat, code);
	if (!pkg || pkg->colours.size() < 2) {
		g_colourStepOriginal(menu, cat, code, dir);
		return;
	}
	int n = (int)pkg->colours.size();
	int worn = WornColour(*pkg, (code >> 8) & 0xff);
	int at = (int)(std::find(pkg->colours.begin(), pkg->colours.end(), worn) - pkg->colours.begin());
	int step = (int8_t)dir < 0 ? -1 : 1;
	int next = pkg->colours[((at + step) % n + n) % n];
	menu[0x54 + cat] = (uint8_t)(next - step); // the game adds step: lands on next, no wrap
	XLS_LOG_INFO("mods: parts: %s %s colour %c -> %c.", pkg->setId.c_str(), kSlotNames[cat], 'A' + worn, 'A' + next);
	SetChosenColour(*pkg, code, next);
	g_colourStepTail(menu, cat, code, dir);
}

// Swatch FUN_00ee5060 thiscall(menu, index, cat, colour): colour 0-3 -> "A".."D", else "".
void __attribute__((thiscall)) Swatch(uint8_t* menu, uint32_t index, uint32_t cat, uint32_t colour)
{
	if (colour > 3 && cat < kPartSlotCount) {
		uint32_t code = MenuCode(menu, cat);
		const PartPackage* pkg = FindPackage(cat, code);
		if (pkg && pkg->colours.size() > 1) {
			colour = (uint32_t)WornColour(*pkg, (code >> 8) & 0xff);
		}
	}
	g_swatchOriginal(menu, index, cat, colour);
}

// Colour-locked predicate FUN_00ee4c40 stdcall(code): true hides the colour row's arrows (stock:
// single-colour parts and sets 0x0c/0x0d/0x0e). It gets no category; a set's parts share one DLC
// slot and one colour list, so the slot alone finds the set.
using ColourLockedFn = uint8_t(__stdcall*)(uint32_t);
ColourLockedFn g_colourLockedOriginal = nullptr;

uint8_t __stdcall ColourLocked(uint32_t code)
{
	if (IsCarrier(code)) {
		if (const PartPackage* pkg = CarrierWorn(g_lastCarrierCat, (code >> 16) & 0xff)) {
			return pkg->colours.size() < 2;
		}
	}
	if (((code & 0xff) & 0xdf) == 0x0e) {
		for (const PartPackage& pkg : g_packages) {
			if (pkg.item == (int)((code >> 16) & 0xff)) {
				return pkg.colours.size() < 2;
			}
		}
	}
	return g_colourLockedOriginal(code);
}

// Descriptor id lookup FUN_00f5c860 cdecl(set, colour, variant, cat): DLC entries exist for colour
// A only, so a DLC code with another colour finds nothing (0x100) and the loadout falls back to
// id 0 (hd2f0000, a part that doesn't exist: fatal "Failed open file"). Our parts keep their
// colour in the code byte; the id is the slot's.
using DescriptorIdFn = uint32_t(__cdecl*)(uint32_t, uint32_t, uint32_t, uint32_t);
DescriptorIdFn g_descriptorIdOriginal = nullptr;

uint32_t __cdecl DescriptorId(uint32_t set, uint32_t colour, uint32_t variant, uint32_t cat)
{
	if (colour != 0 && (set & 0xff) == 0x0e) {
		for (const PartPackage& pkg : g_packages) {
			if (pkg.item == (int)(variant & 0xff)) {
				colour = 0;
				break;
			}
		}
	}
	uint32_t id = g_descriptorIdOriginal(set, colour, variant, cat);
	if (id >= 0x100 && (set & 0xdf) == 0x0e) {
		static int logged = 0;
		if (logged++ < 8) {
			XLS_LOG_WARN("mods: parts: no descriptor for DLC set 0x%02x colour %u variant %u (cat %u), asked by 0x%p.", set & 0xff, colour, variant & 0xff, cat,
			             __builtin_return_address(0));
		}
	}
	return id;
}

// --- Chosen colours. A DLC part has one id for all colours (stock parts have one per colour), so
// the save can't hold a custom part's colour: it is kept here per set and category
// (ModCache\parts\colours.txt, "<set id> <category> <letter>" lines) and put back into the code
// whenever the game turns an id into a code.
std::mutex g_coloursMutex;
std::map<std::string, int> g_chosen;
bool g_chosenLoaded = false;

std::wstring ColoursFile()
{
	return Cfg().modCacheDir + L"parts\\colours.txt";
}

void LoadChosenLocked()
{
	if (g_chosenLoaded) {
		return;
	}
	g_chosenLoaded = true;
	Bytes data;
	if (!ReadWholeFile(ColoursFile(), &data)) {
		return;
	}
	std::string text(data.begin(), data.end()), line;
	size_t pos = 0;
	while (pos < text.size()) {
		size_t end = text.find('\n', pos);
		line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
		pos = end == std::string::npos ? text.size() : end + 1;
		char id[64], cat[16], letter = 0;
		int item = -1;
		int n = sscanf(line.c_str(), "%63s %15s %c %d", id, cat, &letter, &item);
		if (n >= 3 && letter >= 'A' && letter <= 'D') {
			g_chosen[std::string(id) + ":" + cat + (n == 4 ? ":" + std::to_string(item) : std::string())] = letter - 'A';
		}
	}
}

// Keys: "<set id>:<category>" (the set's last colour, worn by a loadout with no choice yet) and,
// for a carrier code, "<set id>:<category>:<slot>" (that loadout's: its alias pair's first slot).
std::string ColourKey(const PartPackage& pkg, uint32_t code)
{
	std::string key = pkg.setId + ":" + kSlotNames[pkg.slot];
	if (IsCarrier(code)) {
		key += ":" + std::to_string(ChoiceItem((code >> 16) & 0xff));
	}
	return key;
}

int ChosenColour(const PartPackage& pkg, uint32_t code)
{
	std::lock_guard<std::mutex> lock(g_coloursMutex);
	LoadChosenLocked();
	auto it = g_chosen.find(ColourKey(pkg, code));
	if (it == g_chosen.end()) {
		it = g_chosen.find(pkg.setId + ":" + kSlotNames[pkg.slot]);
	}
	return it == g_chosen.end() ? -1 : it->second;
}

void SetChosenColour(const PartPackage& pkg, uint32_t code, int colour)
{
	std::lock_guard<std::mutex> lock(g_coloursMutex);
	LoadChosenLocked();
	g_chosen[pkg.setId + ":" + kSlotNames[pkg.slot]] = colour;
	g_chosen[ColourKey(pkg, code)] = colour;
	std::string text;
	for (const auto& c : g_chosen) {
		size_t a = c.first.find(':'), b = c.first.find(':', a + 1);
		text += c.first.substr(0, a) + " " + c.first.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1) + " " + (char)('A' + c.second);
		if (b != std::string::npos) {
			text += " " + c.first.substr(b + 1);
		}
		text += "\n";
	}
	WriteWholeFile(ColoursFile(), Bytes(text.begin(), text.end()));
}

// Apply part FUN_00eed720 thiscall(menu, cat, code): wearing a part resets its colour to 0. For our
// parts with a chosen colour, step to it through the colour step's tail (preview, swatch, codes).
using ApplyFn = void(__attribute__((thiscall)) *)(uint8_t*, uint32_t, uint32_t);
ApplyFn g_applyOriginal = nullptr;

void __attribute__((thiscall)) ApplyPart(uint8_t* menu, uint32_t cat, uint32_t code)
{
	g_applyOriginal(menu, cat, code);
	const PartPackage* pkg = FindPackage(cat, code);
	if (!pkg || pkg->colours.size() < 2 || !g_colourStepTail) {
		return;
	}
	int chosen = ChosenColour(*pkg, code);
	if (chosen < 0) {
		return;
	}
	int worn = WornColour(*pkg, (uint8_t)chosen);
	menu[0x54 + cat] = (uint8_t)(worn - 1); // the tail adds 1
	g_colourStepTail(menu, cat, MenuCode(menu, cat), 1);
}

// DLC part name FUN_008654a0 thiscall(names, cat, variant, language) (DX9 855df0): the 44-byte
// sname.bin name of a DLC slot. The carrier's name is the worn set's.
using DlcNameFn = char*(__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
DlcNameFn g_dlcNameOriginal = nullptr;

char* __attribute__((thiscall)) DlcName(void* names, uint32_t cat, uint32_t variant, uint32_t language)
{
	if ((cat & 0xff) < kPartSlotCount && IsCarrierItem(variant & 0xff)) {
		if (const PartPackage* pkg = CarrierWorn(cat & 0xff, variant & 0xff)) {
			static char buf[kPartSlotCount][0x2c];
			char* b = buf[cat & 0xff];
			snprintf(b, 0x2c, "%s", pkg->name.c_str());
			return b;
		}
	}
	return g_dlcNameOriginal(names, cat, variant, language);
}

// Part step FUN_00ee4ac0 thiscall(menu, &out, cat, dir) (DX9 ed4ca0): Left/Right on a part row
// steps the list (unlocks, faction filter) and returns the new code in out (the current one when
// nothing else is wearable); the menu applies it when it differs from menu+0xa8+cat*4. On the
// carrier, Left/Right step through the sets first (the menu's faction, sets for every faction
// everywhere); past either end the game's step moves on. Coming onto the carrier starts at the
// near end.

// Backup for a set's first load in a session: if the preview hasn't got it after 1.5 s (state 3 at
// preview + g_previewState + cat*4 = loaded; the preview is menu+0x344), it is applied again.
uint32_t g_previewState = 0x20d4;
std::atomic<uint32_t> g_redrawCode[kPartSlotCount];
std::atomic<int> g_redrawPass[kPartSlotCount];    // redraws done for g_redrawCode (two: when loaded, ~1 s later)
std::atomic<DWORD> g_redrawAt[kPartSlotCount];    // tick of the first
std::set<int> g_loadedOnce[kPartSlotCount]; // menu thread only

void NoteCarrierWorn(uint32_t cat, int set, uint32_t code)
{
	if (g_loadedOnce[cat].insert(set).second) {
		g_redrawPass[cat] = 0;
		g_redrawAt[cat] = GetTickCount();
		g_redrawCode[cat] = code;
	}
}

void __attribute__((thiscall)) ApplyPart(uint8_t* menu, uint32_t cat, uint32_t code);


// Menu update FUN_00ef0c20 (DX9 ee0e00), every frame while the customise menu runs.
extern "C" __attribute__((used)) void __stdcall MenuTick(uint8_t* menu)
{
	uint8_t* preview = *(uint8_t**)(menu + 0x344);
	for (uint32_t cat = 0; cat < kPartSlotCount; cat++) {
		uint32_t code = g_redrawCode[cat];
		if (!code) {
			continue;
		}
		if (MenuCode(menu, cat) != code) {
			g_redrawCode[cat] = 0; // moved on before it loaded
			continue;
		}
		if (!preview) {
			continue;
		}
		if (*(int32_t*)(preview + g_previewState + cat * 4) != 3) {
			// never ready: the game keeps retrying a model it didn't find; load it again
			if (GetTickCount() - g_redrawAt[cat] > 1500 && g_redrawPass[cat] < 4) {
				int pass = ++g_redrawPass[cat];
				g_redrawAt[cat] = GetTickCount();
				XLS_LOG_INFO("mods: parts: %s carrier not loaded after 1.5 s, reload %d.", kSlotNames[cat], pass);
				ApplyPart(menu, cat, code);
			}
			continue;
		}
		g_redrawCode[cat] = 0; // loaded
	}
}
extern "C" void* g_menuUpdateTramp;
__attribute__((used)) void* g_menuUpdateTramp = nullptr;
extern "C" void MenuUpdateStub();
asm(".text\n"
    "_MenuUpdateStub:\n"
    "  pushal\n"
    "  push %ecx\n"
    "  call _MenuTick@4\n"
    "  popal\n"
    "  jmp *_g_menuUpdateTramp\n");

using PartStepFn = uint32_t*(__attribute__((thiscall)) *)(uint8_t*, uint32_t*, uint32_t, int);
PartStepFn g_partStepOriginal = nullptr;

uint32_t* __attribute__((thiscall)) PartStep(uint8_t* menu, uint32_t* out, uint32_t cat, int dir)
{
	uint32_t cur = MenuCode(menu, cat);
	if (Cfg().partsAnyFaction) {
		menu[0x72f] = 1; // the menu's own ignore-faction flag: the stock list skips its faction filter too
	}
	if (dir == 0 || cat >= kPartSlotCount || g_carrierSets[cat].empty() || !g_partCodeOriginal) {
		return g_partStepOriginal(menu, out, cat, dir);
	}
	uint32_t* wornSlot = (uint32_t*)(menu + 0xa8 + (cat + *(int32_t*)(menu + 0xa4) * 8) * 4);
	int faction = *(int32_t*)(menu + 0x124);
	bool anyFaction = menu[0x72f] != 0;
	std::vector<int> list;
	for (size_t i = 0; i < g_carrierSets[cat].size(); i++) {
		int f = g_carrierSets[cat][i].faction;
		if (anyFaction || f < 0 || f == faction) {
			list.push_back((int)i);
		}
	}
	// this loadout's carrier slots (its own, whatever slot the code had); a switch wears the other one
	int loadout = *(int32_t*)(menu + 0xa4);
	int curItem = (cur >> 16) & 0xff;
	int alias = AliasItem(faction, loadout, 0);
	int other = curItem == alias ? AliasItem(faction, loadout, 1) : alias;
	uint32_t aliasCode = g_partCodeOriginal(180 + alias, cat);
	uint32_t otherCode = g_partCodeOriginal(180 + other, cat);
	int step = dir < 0 ? -1 : 1;
	if (IsCarrier(cur) && !list.empty()) {
		int at = (int)(std::find(list.begin(), list.end(), CarrierWornIndex((int)cat, (cur >> 16) & 0xff)) - list.begin());
		if (at == (int)list.size()) {
			at = step > 0 ? -1 : (int)list.size(); // worn set not in this faction's list
		}
		int next = at + step;
		if (next >= 0 && next < (int)list.size()) {
			SetCarrierWorn((int)cat, alias, list[next]);
			g_lastCarrierCat = (int)cat;
			XLS_LOG_INFO("mods: parts: %s carrier -> %s (%d/%zu).", kSlotNames[cat], g_carrierSets[cat][list[next]].setId.c_str(), next + 1, list.size());
			*out = otherCode;
			NoteCarrierWorn(cat, list[next], otherCode);
			if (otherCode == *(uint32_t*)(menu + 0xa8 + cat * 4)) {
				ApplyPart(menu, cat, otherCode); // the menu won't (same code): reload the preview, name, colour
			}
			return out;
		}
	}
	t_inPartStep = true;
	uint32_t* r;
	if (IsCarrier(cur)) {
		// leaving the carrier: the list holds every carrier slot, step over them all. The game's step
		// stops on the worn code's own entry, so the worn code is hidden meanwhile (no entry matches).
		uint32_t* worn = wornSlot;
		const uint32_t kNone = 0xfefefefe;
		*worn = kNone;
		r = g_partStepOriginal(menu, out, cat, dir);
		for (int guard = 0; guard < kAliasCount + 2 && IsCarrier(*out); guard++) {
			r = g_partStepOriginal(menu, out, cat, dir);
		}
		*worn = cur;
		if (*out == kNone || IsCarrier(*out)) {
			*out = cur; // nothing else to wear
		}
	}
	else {
		r = g_partStepOriginal(menu, out, cat, dir);
	}
	t_inPartStep = false;
	if (IsCarrier(*out) && !IsCarrier(cur)) {
		*out = aliasCode; // coming onto the carrier: this loadout's slot, at the near end
		if (!list.empty()) {
			SetCarrierWorn((int)cat, alias, step > 0 ? list.front() : list.back());
			NoteCarrierWorn(cat, step > 0 ? list.front() : list.back(), aliasCode);
		}
		g_lastCarrierCat = (int)cat;
	}
	return r;
}

// Archive request FUN_007d3fd0 thiscall(loader, character, cat, code) (DX9 7c5120): logs which
// character slot asks for which part (sync groundwork: what `character` is for the menu preview,
// the local player, remote players and bots). Each (character, cat, code) once, up to 300 lines.
using PartRequestFn = void(__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
PartRequestFn g_partRequestOriginal = nullptr;

void __attribute__((thiscall)) PartRequest(void* loader, uint32_t character, uint32_t cat, uint32_t code)
{
	static std::mutex mutex;
	static std::set<uint64_t> seen;
	{
		std::lock_guard<std::mutex> lock(mutex);
		uint64_t key = (uint64_t)character << 40 | (uint64_t)(cat & 0xff) << 32 | code;
		if (seen.size() < 300 && seen.insert(key).second) {
			XLS_LOG_INFO("mods: parts: request character %u %s code 0x%08x%s (from 0x%p).", character, cat < kPartSlotCount ? kSlotNames[cat] : "?", code,
			             IsCarrier(code) ? " carrier" : "", __builtin_return_address(0));
		}
	}
	// in the stage loop: whose part this is (the loop asks for 4 categories per present player)
	const PartPackage* own = nullptr;
	uint64_t wearer = 0;
	if (t_stagePlayerCount > 0 && IsCarrier(code)) {
		int player = t_stagePlayers[(t_stageRequest / 4) % t_stagePlayerCount];
		wearer = player >= 0 ? SlotMember(player) : 0;
		own = PlayerSet(player, cat, (code >> 16) & 0xff);
		if (own) {
			XLS_LOG_INFO("mods: parts: stage request player %d %s -> %s.", player, kSlotNames[cat], own->setId.c_str());
		}
	}
	else if (IsCarrier(code)) {
		int member = LobbyMemberOfCharacter(character);
		wearer = member >= 0 ? LobbyMember(member) : 0;
		own = member >= 0 ? MemberSet(wearer, cat, (code >> 16) & 0xff) : nullptr;
		if (own) {
			XLS_LOG_INFO("mods: parts: lobby member %d %s -> %s.", member, kSlotNames[cat], own->setId.c_str());
		}
		std::lock_guard<std::mutex> lock(g_loadedMutex);
		g_loaded[character << 8 | (cat & 0xff)] = LoadedPart{code, own};
	}
	if (t_stagePlayerCount > 0) {
		t_stageRequest++;
	}
	t_requestSet = own;
	uint32_t stock = StandInCode(wearer, cat, code);
	if (stock) {
		XLS_LOG_INFO("mods: parts: character %u %s stands in as 0x%08x.", character, cat < kPartSlotCount ? kSlotNames[cat] : "?", stock);
	}
	g_partRequestOriginal(loader, character, cat, stock ? stock : code);
	t_requestSet = nullptr;
}

// The request's archive names (sprintf "CustomParts\%s%02x%02x[%02x]" from prefix, set, item[,
// colour]): for a player wearing a set of their own, "CustomParts\<token><set>[<colour>]".
extern "C" int __cdecl RequestNameSprintf(char* out, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	int n = vsprintf(out, format, args);
	va_end(args);
	if (const PartPackage* own = t_requestSet; own && own->carrierToken.size() == 6) {
		va_start(args, format);
		va_arg(args, const char*);
		unsigned set = va_arg(args, unsigned);
		va_arg(args, unsigned);
		std::string name = "CustomParts\\" + own->carrierToken + Hex2((int)(set & 0xff));
		if (strstr(format, "%02x%02x%02x")) {
			name += Hex2((int)(va_arg(args, unsigned) & 0xff));
		}
		va_end(args);
		n = sprintf(out, "%s", name.c_str());
	}
	return n;
}

// Stage loop DX11 FUN_007d4260 thiscall(loader, character, 0, 2): requests 4 categories for each
// present player (game+0x28[p] != 0): offline players 0-3 twice (f8c6a0 codes, then the infos'),
// online 0-15 once.
using StageRequestFn = void(__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
const DWORD kStageWaitMs = 20000;
StageRequestFn g_stageRequestOriginal = nullptr;

void __attribute__((thiscall)) StageRequest(void* loader, uint32_t character, uint32_t a, uint32_t b)
{
	uint8_t* game = g_gameObject ? *g_gameObject : nullptr;
	t_stagePlayerCount = 0;
	t_stageRequest = 0;
	g_stageSeen = true;
	if (game) {
		FindInfoXuid(game);
		int limit = game[0x256] == 0 ? 4 : kMaxPlayers;
		for (int p = 0; p < limit; p++) {
			if (*(uint32_t*)(game + 0x28 + p * 4) != 0) {
				t_stagePlayers[t_stagePlayerCount++] = p;
			}
		}
	}
	{
		std::lock_guard<std::mutex> lock(g_lobbyMutex);
		g_lobbyPreviews.clear(); // the lobby's previews go away under the match; met again after it
	}
	static std::atomic<int> logged{0};
	bool lobby = xls::SessionPresenceLobby().IsValid();
	if (logged++ < 16) {
		XLS_LOG_INFO("mods: parts: stage parts request (character %u, %d player(s), %s).", character, t_stagePlayerCount, game && game[0x256] ? "online" : lobby ? "lobby, 4 slots" : "offline");
	}
	// A stage loading while a player's set is still downloading would show them without it (invisible, the part
	// missing) until the next load. Match starts wait for downloads, but a Campaign loads its next mission (or one
	// after a join) in the same session: the loading screen waits here instead, with Steam kept running.
	if (lobby && !xls::ContentLocalReady()) {
		DWORD begin = GetTickCount();
		while (!xls::ContentLocalReady() && GetTickCount() - begin < kStageWaitMs) {
			xls::SteamPumpForce();
			Sleep(50);
		}
		XLS_LOG_INFO("mods: parts: stage load waited %lu ms for downloads (%s).", GetTickCount() - begin, xls::ContentLocalReady() ? "all in" : "gave up");
	}
	g_stageRequestOriginal(loader, character, a, b);
	t_stagePlayerCount = -1;
}

// Part id -> code FUN_00f5cae0 cdecl(id, cat). Id 0 of every category is a placeholder
// (0x0500000f: set 0x0f, faction 5) whose colour archive doesn't exist, so loading it is fatal. A
// loadout holding id 0 (a DLC part saved with a colour other than A) gets the default part (id 1)
// instead. Also logs which caller produced it (diagnostics for the colour/save route).

uint32_t __cdecl PartCode(uint32_t id, uint32_t cat)
{
	uint32_t code = g_partCodeOriginal(id, cat);
	if (id == 0 && cat < kPartSlotCount && (code & 0xff) == 0x0f) {
		static int logged = 0;
		if (logged++ < 8) {
			XLS_LOG_WARN("mods: parts: %s id 0 (placeholder) asked for by 0x%p; using the default part.", kSlotNames[cat], __builtin_return_address(0));
		}
		return g_partCodeOriginal(1, cat);
	}
	// a save from before the carrier wears a custom part's own slot (20-68): wear the carrier instead
	// (or the default part when this category has none)
	if (!t_inPartStep && cat < kPartSlotCount && ((code & 0xff) & 0xdf) == 0x0e && id >= 180 + kAliasFirst + kAliasCount && id < 180 + kCarrierItem) {
		static int logged = 0;
		if (logged++ < 8) {
			XLS_LOG_WARN("mods: parts: %s DLC slot %u is no longer used; wearing the %s.", kSlotNames[cat], id - 180, g_carrierSets[cat].empty() ? "default part" : "carrier");
		}
		code = g_partCodeOriginal(g_carrierSets[cat].empty() ? 1 : 180 + kCarrierItem, cat);
	}
	if (const PartPackage* pkg = FindPackage(cat, code)) {
		int chosen = ChosenColour(*pkg, code);
		if (chosen >= 0) {
			code = (code & ~0xff00u) | ((uint32_t)WornColour(*pkg, (uint8_t)chosen) << 8);
		}
	}
	return code;
}

// Part code -> id FUN_00f5c9a0 cdecl(code, cat): logs failed lookups of DLC codes (diagnostics).
using PartIdFn = uint32_t(__cdecl*)(uint32_t, uint32_t);
PartIdFn g_partIdOriginal = nullptr;

uint32_t __cdecl PartId(uint32_t code, uint32_t cat)
{
	uint32_t id = g_partIdOriginal(code, cat);
	if (id >= 0x100 && ((code & 0xff) & 0xdf) == 0x0e) {
		static int logged = 0;
		if (logged++ < 8) {
			XLS_LOG_WARN("mods: parts: no id for DLC code 0x%08x (cat %u), asked by 0x%p.", code, cat, __builtin_return_address(0));
		}
	}
	return id;
}


const uint8_t kColourStepPrologue[] = {0x8a, 0x44, 0x24, 0x08, 0x56, 0x8b, 0xf1};      // mov al,[esp+8]; push esi; mov esi,ecx
const uint8_t kColourStepBody[] = {0x8a, 0x4c, 0x24, 0x10, 0x57, 0x8b, 0x7c, 0x24, 0x0c}; // at +0x34: mov cl,[esp+0x10]; push edi; mov edi,[esp+0xc]
const uint8_t kColourLockedPrologue[] = {0x8b, 0x44, 0x24, 0x04, 0x50};               // mov eax,[esp+4]; push eax
const uint8_t kDescriptorIdPrologue[] = {0x0f, 0xb6, 0x4c, 0x24, 0x0c, 0x0f, 0xb6, 0x54, 0x24, 0x08}; // movzx ecx,[esp+0xc]; movzx edx,[esp+8]
const uint8_t kPartCodePrologue[] = {0x8b, 0x44, 0x24, 0x04, 0x3d, 0xb4, 0x00, 0x00, 0x00}; // mov eax,[esp+4]; cmp eax,0xb4
const uint8_t kPartIdPrologue[] = {0x51, 0x8a, 0x4c, 0x24, 0x08, 0x80, 0xe1, 0xdf};       // push ecx; mov cl,[esp+8]; and cl,0xdf
const uint8_t kApplyPrologue[] = {0x56, 0x8b, 0xf1, 0x57, 0x8b, 0x7c, 0x24, 0x0c};       // push esi; mov esi,ecx; push edi; mov edi,[esp+0xc]
const uint8_t kPartStepPrologue[] = {0x53, 0x8b, 0x5c, 0x24, 0x0c, 0x55, 0x8b, 0xe9};   // push ebx; mov ebx,[esp+0xc]; push ebp; mov ebp,ecx
const uint8_t kDlcNamePrologue[] = {0x53, 0x8a, 0x5c, 0x24, 0x08, 0x56, 0x8b, 0xf1};    // push ebx; mov bl,[esp+8]; push esi; mov esi,ecx
const uint8_t kMenuUpdatePrologue[] = {0x83, 0xec, 0x08, 0x53, 0x56, 0x8b, 0xf1};      // sub esp,8; push ebx; push esi; mov esi,ecx
const uint8_t kPartRequestPrologue[] = {0x81, 0xec, 0x10, 0x01, 0x00, 0x00};       // sub esp,0x110
const uint8_t kStageRequestPrologue[] = {0x51, 0x80, 0xb9, 0x20, 0x95, 0x03, 0x00, 0x00}; // push ecx; cmp byte [ecx+0x39520],0
const uint8_t kSwatchPrologue[] = {0x83, 0xec, 0x24, 0x8b, 0x54, 0x24, 0x2c};          // sub esp,0x24; mov edx,[esp+0x2c]

// VAs per exe (LP2DX11.exe, LP2DX9.exe); every prologue is checked before patching.
struct MenuVas {
	uint32_t step, swatch, locked, apply, descriptorId, partCode, partId, partStep, dlcName, menuUpdate, previewState, partRequest;
	uint32_t stageRequest, nameSprintf[2], sprintfFn, game, unitParts, slotMap;
};
const MenuVas kMenuVas[kBuildCount] = {
	{0xeeb9a0, 0xee5060, 0xee4c40, 0xeed720, 0xf5c860, 0xf5cae0, 0xf5c9a0, 0xee4ac0, 0x8654a0, 0xef0c20, 0x20d4, 0x7d3fd0,
	 0x7d4260, {0x7d4097, 0x7d4118}, 0x1224239, 0x18520c0, 0x6f70, 0x7e5d10}, // DX11
	{0xedbb80, 0xed5240, 0xed4e20, 0xedd900, 0xf4cb40, 0xf4cdc0, 0xf4cc80, 0xed4ca0, 0x855df0, 0xee0e00, 0x20c4, 0x7c5120,
	 0x7c53b0, {0x7c51e7, 0x7c5268}, 0x1213e59, 0x1842020, 0x6f60, 0x7d6e50}, // DX9
	{0xeebd70, 0xee5420, 0xee5000, 0xeedaf0, 0xf5cce0, 0xf5cf60, 0xf5ce20, 0xee4e80, 0x865850, 0xef0ff0, 0x20d4, 0x7d40f0,
	 0x7d4380, {0x7d41b7, 0x7d4238}, 0x12245c8, 0x18530c0, 0x6f70, 0x7e5e30}, // DX11 1.1
	{0xedbc20, 0xed52e0, 0xed4ec0, 0xedd9a0, 0xf4ce20, 0xf4d0a0, 0xf4cf60, 0xed4d40, 0x856090, 0xee0ea0, 0x20c4, 0x7c5290,
	 0x7c5520, {0x7c5357, 0x7c53d8}, 0x1214028, 0x1842020, 0x6f60, 0x7d6fb0}, // DX9 1.1
};

const uint8_t kPreviewApplyPrologue[] = {0x8b, 0x44, 0x24, 0x08, 0x56, 0x57, 0x8b, 0x7c, 0x24, 0x0c}; // mov eax,[esp+8]; push esi; push edi; mov edi,[esp+0xc]
const uint8_t kPreviewTickPrologue[] = {0x51, 0x53, 0x55, 0x56, 0x33, 0xdb, 0x57};                  // push ecx; push ebx; push ebp; push esi; xor ebx,ebx; push edi
const uint8_t kPreviewVisiblePrologue[] = {0x8b, 0x41, 0x04, 0x8b, 0xd0, 0x80, 0xe2, 0x07};         // mov eax,[ecx+4]; mov edx,eax; and dl,7
const uint8_t kSetTextPrologue[] = {0x8b, 0x44, 0x24, 0x08, 0x8b, 0x54, 0x24, 0x04};                // mov eax,[esp+8]; mov edx,[esp+4]
const uint8_t kPreviewSetPartPrologue[] = {0x56, 0x8b, 0xf1, 0x8b, 0x4c, 0x24, 0x0c, 0x57};         // push esi; mov esi,ecx; mov ecx,[esp+0xc]; push edi

// Lobby previews wear their members' sets.
void InstallLobbyPreviews(uint8_t* base, const LobbyVas& va)
{
	auto at = [&](uint32_t v) { return base + (v - 0x400000); };
	if (memcmp(at(va.previewSetPart), kPreviewSetPartPrologue, sizeof(kPreviewSetPartPrologue)) != 0) {
		XLS_LOG_WARN("mods: parts: preview code not as expected; lobby previews show our choices.");
		return;
	}
	g_lobbyRebase = (uintptr_t)base - 0x400000;
	g_previewSetPart = (PreviewSetPartFn)at(va.previewSetPart);
	g_previewTickTramp = Detour(at(va.previewTick), kPreviewTickPrologue, sizeof(kPreviewTickPrologue), (void*)&PreviewTickStub);
	if (!g_previewTickTramp) {
		XLS_LOG_WARN("mods: parts: preview update not as expected; lobby previews show our choices.");
		return;
	}
	g_previewScan = kPreviewScanScreens[&va - kLobbyVas];
	g_lobbyVas = &va; // before the apply hook can run
	g_previewApplyTramp = Detour(at(va.previewApply), kPreviewApplyPrologue, sizeof(kPreviewApplyPrologue), (void*)&PreviewApplyStub);
	g_previewVisibleOriginal = (PreviewVisibleFn)Detour(at(va.previewVisible), kPreviewVisiblePrologue, sizeof(kPreviewVisiblePrologue), (void*)&PreviewVisible);
	if (!g_previewVisibleOriginal) {
		XLS_LOG_WARN("mods: parts: preview visibility not as expected; lobby members show our choices while downloading.");
	}
	g_setTextOriginal = (SetTextFn)Detour(at(va.setText), kSetTextPrologue, sizeof(kSetTextPrologue), (void*)&SetText);
	if (!g_setTextOriginal) {
		XLS_LOG_WARN("mods: parts: text setter not as expected; lobby names show no download progress.");
	}
	XLS_LOG_INFO("mods: parts: lobby previews %s.", g_previewApplyTramp ? "wear their members' sets" : "not hooked (preview apply not as expected)");
}

void InstallMenuColours(uint8_t* base, const MenuVas& va)
{
	auto at = [&](uint32_t v) { return base + (v - 0x400000); };
	uint8_t* step = at(va.step);
	uint8_t* body = step + 0x34;
	if (memcmp(body, kColourStepBody, sizeof(kColourStepBody)) != 0 || memcmp(step, kColourStepPrologue, sizeof(kColourStepPrologue)) != 0 ||
	    memcmp(at(va.swatch), kSwatchPrologue, sizeof(kSwatchPrologue)) != 0 || memcmp(at(va.apply), kApplyPrologue, sizeof(kApplyPrologue)) != 0) {
		XLS_LOG_WARN("mods: parts: customise menu not as expected; custom parts keep one colour.");
		return;
	}
	// the tail entry: push esi; mov esi,ecx; jmp body (the stack as the body expects it)
	auto* tail = (uint8_t*)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!tail) {
		return;
	}
	tail[0] = 0x56;
	tail[1] = 0x8b;
	tail[2] = 0xf1;
	tail[3] = 0xe9;
	int32_t rel = (int32_t)(body - (tail + 8));
	memcpy(tail + 4, &rel, 4);
	FlushInstructionCache(GetCurrentProcess(), tail, 16);
	g_colourStepTail = (ColourStepFn)tail;
	g_partCodeOriginal = (PartCodeFn)Detour(at(va.partCode), kPartCodePrologue, sizeof(kPartCodePrologue), (void*)&PartCode);
	g_partIdOriginal = (PartIdFn)Detour(at(va.partId), kPartIdPrologue, sizeof(kPartIdPrologue), (void*)&PartId);
	g_descriptorIdOriginal = (DescriptorIdFn)Detour(at(va.descriptorId), kDescriptorIdPrologue, sizeof(kDescriptorIdPrologue), (void*)&DescriptorId);
	g_colourStepOriginal = (ColourStepFn)Detour(step, kColourStepPrologue, sizeof(kColourStepPrologue), (void*)&ColourStep);
	g_swatchOriginal = (SwatchFn)Detour(at(va.swatch), kSwatchPrologue, sizeof(kSwatchPrologue), (void*)&Swatch);
	g_colourLockedOriginal = (ColourLockedFn)Detour(at(va.locked), kColourLockedPrologue, sizeof(kColourLockedPrologue), (void*)&ColourLocked);
	g_applyOriginal = (ApplyFn)Detour(at(va.apply), kApplyPrologue, sizeof(kApplyPrologue), (void*)&ApplyPart);
	if (g_applyOriginal) {
		g_partStepOriginal = (PartStepFn)Detour(at(va.partStep), kPartStepPrologue, sizeof(kPartStepPrologue), (void*)&PartStep);
	}
	g_previewState = va.previewState;
	g_partRequestOriginal = (PartRequestFn)Detour(at(va.partRequest), kPartRequestPrologue, sizeof(kPartRequestPrologue), (void*)&PartRequest);
	int names = 0;
	if (g_partRequestOriginal) {
		// the request's two archive name sprintf calls -> RequestNameSprintf (call rel32 checked)
		for (uint32_t site : va.nameSprintf) {
			uint8_t* call = at(site);
			if (call[0] == 0xe8 && call + 5 + *(int32_t*)(call + 1) == at(va.sprintfFn)) {
				int32_t rel = (int32_t)((uint8_t*)&RequestNameSprintf - (call + 5));
				DWORD old = 0;
				if (VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old)) {
					memcpy(call + 1, &rel, 4);
					VirtualProtect(call + 1, 4, old, &old);
					FlushInstructionCache(GetCurrentProcess(), call, 5);
					names++;
				}
			}
		}
		if (names == 2) {
			g_gameObject = (uint8_t**)at(va.game);
			g_unitParts = va.unitParts;
			if (memcmp(at(va.slotMap), "\x81\xec\xd8\x00\x00\x00\x53", 7) == 0) {
				g_slotMap = (SlotMapFn)at(va.slotMap); // sub esp,0xd8; push ebx
			}
			g_stageRequestOriginal = (StageRequestFn)Detour(at(va.stageRequest), kStageRequestPrologue, sizeof(kStageRequestPrologue), (void*)&StageRequest);
		}
	}
	XLS_LOG_INFO("mods: parts: per-player sets: names %d, stage %d.", names, !!g_stageRequestOriginal);
	g_menuUpdateTramp = Detour(at(va.menuUpdate), kMenuUpdatePrologue, sizeof(kMenuUpdatePrologue), (void*)&MenuUpdateStub);
	g_dlcNameOriginal = (DlcNameFn)Detour(at(va.dlcName), kDlcNamePrologue, sizeof(kDlcNamePrologue), (void*)&DlcName);
	XLS_LOG_INFO("mods: parts: customise menu colours hooked (code %d, id %d, descriptor %d, step %d, swatch %d, arrows %d, apply %d, part step %d, name %d, redraw %d, request log %d).", !!g_partCodeOriginal,
	             !!g_partIdOriginal, !!g_descriptorIdOriginal, !!g_colourStepOriginal, !!g_swatchOriginal, !!g_colourLockedOriginal, !!g_applyOriginal, !!g_partStepOriginal, !!g_dlcNameOriginal, !!g_menuUpdateTramp, !!g_partRequestOriginal);
}

const uint8_t kPathPrologue[] = {0x81, 0xec, 0xd0, 0x00, 0x00, 0x00, 0x53, 0x55, 0x8b, 0xac, 0x24, 0xe4, 0x00, 0x00, 0x00, 0x56, 0x8b, 0xf1, 0xb8};
const uint32_t kPathRvas[kBuildCount] = {0xb664b0 /* DX11 */, 0xb56650 /* DX9 */, 0xb66930 /* DX11 1.1 */, 0xb56930 /* DX9 1.1 */};

}

void PartsIndex(std::unordered_map<std::wstring, std::wstring>* index)
{
	for (const PartPackage& pkg : PartPackages()) {
		std::wstring dir = pkg.root + L"Content\\nativePC\\arcXmlTmpPC\\CustomParts\\";
		for (int dset : {0x0e, 0x2e}) {
			for (int c = 1; c < 4; c++) {
				std::string name = std::string(kPrefixes[pkg.slot]) + Hex2(dset) + Hex2(pkg.item) + Hex2(c) + ".arc";
				std::wstring wname = Utf8ToWide(name.c_str());
				(*index)[L"nativepc\\arcxmltmppc\\customparts\\" + wname] = dir + wname;
			}
		}
	}
}

bool PartsCarrierRedirect(const std::wstring& path, std::wstring* out)
{
	MemScope memScope(kMemParts);
	// a carrier slot's archive <pfx><0e|2e><slot>[<colour>].arc in its package
	std::wstring lower = LowerW(path);
	if (lower.find(L"\\modcache\\parts\\pkg\\carrier_") == std::wstring::npos) {
		return false;
	}
	std::wstring name = lower.substr(lower.rfind(L'\\') + 1);
	// a player's own set (RequestNameSprintf): <token><set>[<colour>].arc -> that set's build
	if ((name.size() == 12 || name.size() == 14) && name[2] == L'z' && name.compare(name.size() - 4, 4, L".arc") == 0) {
		std::lock_guard<std::mutex> lock(g_remoteMutex);
		for (int s = 0; s < kPartSlotCount; s++) {
			std::vector<const PartPackage*> all;
			for (const PartPackage& pkg : g_carrierSets[s]) {
				all.push_back(&pkg);
			}
			for (const PartPackage& pkg : g_remoteSets[s]) {
				all.push_back(&pkg);
			}
			for (const PartPackage* found : all) {
				const PartPackage& pkg = *found;
				if (pkg.carrierToken.size() == 6 && name.compare(0, 6, Utf8ToWide(pkg.carrierToken.c_str())) == 0) {
					*out = pkg.root + L"Content\\nativePC\\arcXmlTmpPC\\CustomParts\\" + Utf8ToWide(kPrefixes[s]) + name.substr(6, 2) +
					       Utf8ToWide(Hex2(kCarrierItem).c_str()) + name.substr(8);
					static std::atomic<int> logged{0};
					if (logged++ < 64) {
						XLS_LOG_INFO("mods: parts: player set %s %s -> %s", pkg.setId.c_str(), kSlotNames[s], WideToUtf8(out->c_str()).c_str());
					}
					return true;
				}
			}
		}
	}
	if ((name.size() != 10 && name.size() != 12) || name.compare(name.size() - 4, 4, L".arc") != 0 || (name.compare(2, 2, L"0e") != 0 && name.compare(2, 2, L"2e") != 0)) {
		return false;
	}
	int cat = -1;
	for (int s = 0; s < kPartSlotCount; s++) {
		if (name[0] == (wchar_t)kPrefixes[s][0] && name[1] == (wchar_t)kPrefixes[s][1]) {
			cat = s;
		}
	}
	int item = (int)wcstol(name.substr(4, 2).c_str(), nullptr, 16);
	const PartPackage* worn = cat >= 0 && IsCarrierItem(item) ? CarrierWorn(cat, item) : nullptr;
	if (!worn) {
		return false;
	}
	*out = worn->root + L"Content\\nativePC\\arcXmlTmpPC\\CustomParts\\" + name.substr(0, 4) + Utf8ToWide(Hex2(kCarrierItem).c_str()) + name.substr(6);
	static std::atomic<int> logged{0};
	if (logged++ < 64) {
		XLS_LOG_INFO("mods: parts: carrier slot %d %s -> %s", item, kSlotNames[cat], WideToUtf8(out->c_str()).c_str());
	}
	return true;
}

bool PartsTryInstallPathHook(unsigned char* base)
{
	// runs before the build is known (from the first ticks, while SteamStub decrypts): the prologue decides
	uint8_t* fn = nullptr;
	int build = -1;
	for (int b = 0; b < kBuildCount; b++) {
		if (memcmp(base + kPathRvas[b], kPathPrologue, sizeof(kPathPrologue)) == 0) {
			fn = base + kPathRvas[b];
			build = b;
		}
	}
	if (!fn) {
		return false;
	}
	const size_t len = 8; // sub esp,0xd0; push ebx; push ebp
	auto* tramp = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!tramp) {
		return false;
	}
	memcpy(tramp, fn, len);
	tramp[len] = 0xe9;
	int32_t back = (int32_t)((fn + len) - (tramp + len + 5));
	memcpy(tramp + len + 1, &back, 4);
	FlushInstructionCache(GetCurrentProcess(), tramp, 32);
	g_pathOriginal = (PathFn)tramp;
	uint8_t patch[8] = {0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
	int32_t rel = (int32_t)((uint8_t*)&PartPath - (fn + 5));
	memcpy(patch + 1, &rel, 4);
	DWORD old = 0;
	if (!VirtualProtect(fn, len, PAGE_EXECUTE_READWRITE, &old)) {
		return false;
	}
	memcpy(fn, patch, len);
	VirtualProtect(fn, len, old, &old);
	FlushInstructionCache(GetCurrentProcess(), fn, len);
	XLS_LOG_INFO("mods: parts: path builder hooked at 0x%p.", fn);
	InstallMenuColours(base, kMenuVas[build]);
	InstallLobbyPreviews(base, kLobbyVas[build]);
	return true;
}


void* Detour(uint8_t* fn, const uint8_t* expect, size_t length, void* detour)
{
	if (memcmp(fn, expect, length) != 0) {
		return nullptr;
	}
	auto* tramp = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!tramp) {
		return nullptr;
	}
	memcpy(tramp, fn, length);
	tramp[length] = 0xe9;
	int32_t back = (int32_t)((fn + length) - (tramp + length + 5));
	memcpy(tramp + length + 1, &back, 4);
	FlushInstructionCache(GetCurrentProcess(), tramp, 32);
	uint8_t patch[16];
	memset(patch, 0x90, sizeof(patch));
	patch[0] = 0xe9;
	int32_t rel = (int32_t)((uint8_t*)detour - (fn + 5));
	memcpy(patch + 1, &rel, 4);
	DWORD old = 0;
	if (!VirtualProtect(fn, length, PAGE_EXECUTE_READWRITE, &old)) {
		return nullptr;
	}
	memcpy(fn, patch, length);
	VirtualProtect(fn, length, old, &old);
	FlushInstructionCache(GetCurrentProcess(), fn, length);
	return tramp;
}

}
