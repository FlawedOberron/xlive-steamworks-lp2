#include "mods/received.h"

#include "core/log.h"
#include "core/utils.h"
#include "mods/package.h"

#include <windows.h>
#include <shlobj.h>

#include <ctype.h>
#include <string.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace xls::mods {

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
}
