#include "mods/unpack.h"

#include "core/utils.h"
#include "mods/package.h"

#include <string.h>

#include <algorithm>

namespace xls::mods {

bool SafeEntryName(const std::string& name)
{
	if (name.find(':') != std::string::npos || name.find('\\') != std::string::npos) {
		return false;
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
