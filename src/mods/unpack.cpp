#include "mods/unpack.h"

#include "core/utils.h"
#include "mods/package.h"

#include <ctype.h>
#include <string.h>

#include <algorithm>

namespace xls::mods {

bool SafeEntryName(const std::string& name)
{
	if (name.find(':') != std::string::npos || name.find('\\') != std::string::npos) {
		return false;
	}
	for (char c : name) {
		if ((unsigned char)c < 0x20 || c == 0x7f) {
			return false;
		}
	}
	size_t start = 0;
	while (start <= name.size()) {
		size_t end = name.find('/', start);
		std::string part = name.substr(start, end == std::string::npos ? std::string::npos : end - start);
		if (part.empty() || part == "." || part == "..") {
			return end == std::string::npos && part.empty() && start > 0; // a trailing '/' (folder entry) only
		}
		if (end == std::string::npos) {
			break;
		}
		start = end + 1;
	}
	return true;
}

namespace {

const size_t kMapMaxEntries = 4096;
const uint64_t kMapMaxTotal = 2048ull << 20;  // unpacked, the whole package
const uint32_t kMapMaxJson = 4u << 20;       // bot routes (nav_zones) and scripts are in it: 80 KB+ on real maps
const uint32_t kMapMaxThumbnail = 8u << 20;

bool EndsWith(const std::string& lower, const char* ext)
{
	size_t n = strlen(ext);
	return lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0;
}

// Never in a map package: things Windows (or a script host) would run, and archives inside the archive.
bool ForbiddenName(const std::string& lower)
{
	static const char* const kExts[] = {".exe", ".dll", ".asi", ".sys", ".drv", ".ocx", ".cpl", ".scr", ".com", ".pif", ".bat",
	                                    ".cmd", ".ps1", ".psm1", ".vbs", ".vbe", ".js", ".jse", ".wsf", ".wsh", ".hta", ".msi",
	                                    ".msp", ".lnk", ".url", ".reg", ".inf", ".jar", ".py", ".sh", ".zip", ".7z", ".rar"};
	for (const char* ext : kExts) {
		if (EndsWith(lower, ext)) {
			return true;
		}
	}
	return false;
}

}

bool ValidateMapPackage(const Zip& zip, bool contents, std::string* why)
{
	auto fail = [why](const std::string& what) {
		if (why) {
			*why = what;
		}
		return false;
	};
	if (zip.Entries().size() > kMapMaxEntries) {
		return fail("too many files in the package");
	}
	if (!zip.Verify(false, kMapMaxTotal, why)) {
		return false;
	}
	bool manifest = false;
	for (const ZipEntry& e : zip.Entries()) {
		std::string lower = e.name;
		for (char& c : lower) {
			c = (char)tolower((unsigned char)c);
		}
		if (ForbiddenName(lower)) {
			return fail("\"" + e.name + "\" is not a file a map package may contain");
		}
		bool topLevel = lower.find('/') == std::string::npos;
		if (lower == "map.json") {
			manifest = true;
			if (e.size > kMapMaxJson) {
				return fail("map.json is too large");
			}
		}
		else if (lower == "thumbnail.rtexture") {
			if (e.size > kMapMaxThumbnail) {
				return fail("thumbnail.rTexture is too large");
			}
		}
		else if (lower.compare(0, 9, "nativepc/") == 0) {
			if (!SafeEntryName(e.name)) {
				return fail("unsafe file name \"" + e.name + "\" in the package");
			}
		}
		else if (!(topLevel && (EndsWith(lower, ".txt") || EndsWith(lower, ".md")))) {
			return fail("unexpected file \"" + e.name + "\" in the package (only map.json, thumbnail.rTexture and nativePC/ belong)");
		}
	}
	if (!manifest) {
		return fail("the package has no map.json");
	}
	if (!contents) {
		return true;
	}
	for (const ZipEntry& e : zip.Entries()) {
		Bytes data;
		if (!zip.Read(e, &data)) {
			return fail("\"" + e.name + "\" is damaged (its checksum doesn't match) or can't be read");
		}
		std::string lower = e.name;
		for (char& c : lower) {
			c = (char)tolower((unsigned char)c);
		}
		if (lower == "thumbnail.rtexture" && (data.size() < 0x14 || memcmp(data.data(), "TEX\0", 4) != 0)) {
			return fail("thumbnail.rTexture is not an rTexture");
		}
		if (lower.compare(0, 9, "nativepc/") != 0) {
			continue;
		}
		if (data.size() >= 2 && ((data[0] == 'M' && data[1] == 'Z') || (data[0] == 'P' && data[1] == 'K'))) {
			return fail("\"" + e.name + "\" is a program or an archive, not a game file");
		}
		if (EndsWith(lower, ".arc")) {
			std::vector<ArcEntry> entries;
			if (!ArcRead(data, &entries)) {
				return fail("\"" + e.name + "\" is not a readable archive");
			}
			for (const ArcEntry& a : entries) {
				if (!ArcSafeName(a.name)) {
					return fail("\"" + e.name + "\" holds an entry with an unsafe name");
				}
			}
		}
	}
	return true;
}

bool UnpackPackage(const std::wstring& zipPath, int from, int to, const std::wstring& dir, UnpackResult* r)
{
	Zip zip;
	auto fail = [&](const std::string& what) {
		r->notes += what;
		return false;
	};
	if (!zip.Open(zipPath)) {
		return fail("cannot read the package");
	}
	// everything checked (and read once, crc32 against the archive) before the first file is written
	std::string why;
	if (!ValidateMapPackage(zip, true, &why)) {
		return fail("refused: " + why);
	}
	for (const ZipEntry& e : zip.Entries()) {
		if (_stricmp(e.name.c_str(), "thumbnail.rTexture") == 0) {
			Bytes data;
			if (!zip.Read(e, &data) || !WriteWholeFile(dir + L"thumbnail.rTexture", data)) {
				r->notes += "cannot unpack thumbnail.rTexture; ";
			}
			continue;
		}
		if (_strnicmp(e.name.c_str(), "nativePC/", 9) != 0 || e.name.back() == '/') {
			continue;
		}
		if (!SafeEntryName(e.name)) {
			return fail("unsafe file name \"" + e.name + "\" in the package, not used");
		}
		Bytes data;
		if (!zip.Read(e, &data)) {
			return fail("cannot read " + e.name + " from the package");
		}
		std::string rel = RenumberName(e.name, from, to);
		std::wstring out = dir + Utf8ToWide(rel.c_str());
		std::replace(out.begin(), out.end(), L'/', L'\\');
		size_t dot = rel.find_last_of('.');
		if (dot != std::string::npos && _stricmp(rel.c_str() + dot, ".arc") == 0) {
			std::vector<ArcEntry> entries;
			if (!ArcRead(data, &entries)) {
				return fail(e.name + " is not a readable archive");
			}
			for (ArcEntry& entry : entries) {
				entry.name = RenumberName(entry.name, from, to);
				r->refs += Renumber(entry.data.data(), entry.data.size(), from, to);
			}
			Bytes().swap(data); // the packed archive, before the rewritten one is written (address space)
			if (!ArcWriteFile(out, entries)) {
				return fail("cannot write " + WideToUtf8(out.c_str()));
			}
		}
		else {
			r->refs += Renumber(data.data(), data.size(), from, to);
			if (!WriteWholeFile(out, data)) {
				return fail("cannot write " + WideToUtf8(out.c_str()));
			}
		}
		r->files++;
	}
	return r->files > 0;
}

}
