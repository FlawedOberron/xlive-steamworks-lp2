#include "mods/package.h"

#include "core/utils.h"

#include "third-party/puff.h"

#include <windows.h>

#include <string.h>

#include <algorithm>
#include <functional>
#include <set>

namespace xls::mods {

bool ReadWholeFile(const std::wstring& path, Bytes* out)
{
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return false;
	}
	LARGE_INTEGER size{};
	bool ok = GetFileSizeEx(file, &size) && size.QuadPart < (1LL << 31);
	if (ok) {
		out->resize((size_t)size.QuadPart);
		DWORD got = 0;
		ok = out->empty() || (ReadFile(file, out->data(), (DWORD)out->size(), &got, nullptr) && got == out->size());
	}
	CloseHandle(file);
	return ok;
}

bool WriteWholeFile(const std::wstring& path, const Bytes& data)
{
	for (size_t i = 3; i < path.size(); i++) {
		if (path[i] == L'\\' || path[i] == L'/') {
			CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
		}
	}
	std::wstring temp = path + L".tmp";
	HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return false;
	}
	DWORD wrote = 0;
	bool ok = data.empty() || (WriteFile(file, data.data(), (DWORD)data.size(), &wrote, nullptr) && wrote == data.size());
	CloseHandle(file);
	return ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::wstring CacheName(const char* type, const std::string& name, const std::string& hash)
{
	std::wstring safe;
	for (wchar_t c : Utf8ToWide(name.c_str())) {
		if (safe.size() >= 40) {
			break;
		}
		safe += c < 32 || wcschr(L"<>:\"/\\|?*", c) ? L'-' : c;
	}
	while (!safe.empty() && (safe.back() == L' ' || safe.back() == L'.')) {
		safe.pop_back();
	}
	while (!safe.empty() && safe[0] == L' ') {
		safe.erase(0, 1);
	}
	return Utf8ToWide(type) + L"_" + (safe.empty() ? L"Unnamed" : safe) + L"_" + Utf8ToWide(hash.c_str());
}

std::string CacheNameHash(const std::wstring& name)
{
	size_t at = name.find_last_of(L'_');
	return WideToUtf8((at == std::wstring::npos ? name : name.substr(at + 1)).c_str());
}

namespace {

uint16_t U16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t U32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
void Put32(Bytes& b, uint32_t v)
{
	for (int i = 0; i < 4; i++) {
		b.push_back((uint8_t)(v >> (8 * i)));
	}
}

bool Inflate(const uint8_t* src, size_t srcSize, size_t outSize, Bytes* out)
{
	out->resize(outSize);
	unsigned long destLength = (unsigned long)outSize;
	unsigned long sourceLength = (unsigned long)srcSize;
	return puff(out->data(), &destLength, src, &sourceLength) == 0 && destLength == outSize;
}

char Lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

}

uint32_t Crc32(const uint8_t* data, size_t size, uint32_t crc)
{
	static const struct Table {
		uint32_t v[256];
		Table()
		{
			for (uint32_t i = 0; i < 256; i++) {
				uint32_t c = i;
				for (int k = 0; k < 8; k++) {
					c = c & 1 ? (c >> 1) ^ 0xedb88320 : c >> 1;
				}
				v[i] = c;
			}
		}
	} table;
	crc = ~crc;
	for (size_t i = 0; i < size; i++) {
		crc = table.v[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
	}
	return ~crc;
}

namespace {

// size bytes of file at offset
bool ReadAt(HANDLE file, uint64_t offset, size_t size, uint8_t* out)
{
	LARGE_INTEGER at;
	at.QuadPart = (LONGLONG)offset;
	DWORD got = 0;
	return SetFilePointerEx(file, at, nullptr, FILE_BEGIN) && (size == 0 || (ReadFile(file, out, (DWORD)size, &got, nullptr) && got == size));
}

struct File {
	HANDLE h;
	explicit File(const std::wstring& path) : h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)) {}
	~File()
	{
		if (h != INVALID_HANDLE_VALUE) {
			CloseHandle(h);
		}
	}
};

}

bool Zip::Open(const std::wstring& path)
{
	m_entries.clear();
	m_path = path;
	File file(path);
	LARGE_INTEGER size{};
	if (file.h == INVALID_HANDLE_VALUE || !GetFileSizeEx(file.h, &size) || size.QuadPart < 22 || size.QuadPart >= (1LL << 32)) {
		return false;
	}
	m_size = (uint64_t)size.QuadPart;
	// End of central directory: last 'PK\5\6' within the final 64 KB + 22 bytes.
	uint64_t total = (uint64_t)size.QuadPart;
	size_t tailSize = (size_t)std::min<uint64_t>(total, 65535 + 22);
	Bytes tail(tailSize);
	if (!ReadAt(file.h, total - tailSize, tailSize, tail.data())) {
		return false;
	}
	size_t eocd = 0;
	bool found = false;
	for (size_t i = tailSize - 22 + 1; i-- > 0;) {
		if (U32(&tail[i]) == 0x06054b50) {
			eocd = i;
			found = true;
			break;
		}
	}
	if (!found) {
		return false;
	}
	uint32_t count = U16(&tail[eocd + 10]);
	uint32_t dirSize = U32(&tail[eocd + 12]);
	uint64_t dirAt = U32(&tail[eocd + 16]);
	if (dirAt + dirSize > total) {
		return false;
	}
	Bytes dir(dirSize);
	if (!ReadAt(file.h, dirAt, dirSize, dir.data())) {
		return false;
	}
	size_t at = 0;
	for (uint32_t i = 0; i < count; i++) {
		if (at + 46 > dir.size() || U32(&dir[at]) != 0x02014b50) {
			return false;
		}
		const uint8_t* h = &dir[at];
		ZipEntry e;
		e.flags = U16(h + 8);
		e.method = U16(h + 10);
		e.crc = U32(h + 16);
		e.compressedSize = U32(h + 20);
		e.size = U32(h + 24);
		uint16_t nameLength = U16(h + 28), extra = U16(h + 30), comment = U16(h + 32);
		e.localHeader = U32(h + 42);
		if (at + 46 + nameLength > dir.size()) {
			return false;
		}
		if ((uint64_t)e.localHeader + 30 > total) {
			return false;
		}
		e.name.assign((const char*)h + 46, nameLength);
		for (char& c : e.name) {
			c = c == '\\' ? '/' : c;
		}
		if (!e.name.empty() && e.name.back() != '/') {
			m_entries.push_back(e);
		}
		at += 46 + nameLength + extra + comment;
	}
	return true;
}

const ZipEntry* Zip::Find(const std::string& name) const
{
	for (const ZipEntry& e : m_entries) {
		if (e.name.size() == name.size() && _strnicmp(e.name.c_str(), name.c_str(), name.size()) == 0) {
			return &e;
		}
	}
	return nullptr;
}

// Where entry e's data starts: its local header is there and names it as the central directory does, and the data
// ends inside the file.
bool Zip::LocalData(const ZipEntry& e, void* handle, uint64_t* at) const
{
	uint8_t h[30];
	if (!ReadAt((HANDLE)handle, e.localHeader, sizeof(h), h) || U32(h) != 0x04034b50 || U16(h + 26) != e.name.size()) {
		return false;
	}
	*at = (uint64_t)e.localHeader + 30 + U16(h + 26) + U16(h + 28);
	return *at + e.compressedSize <= m_size;
}

bool Zip::Read(const ZipEntry& e, Bytes* out) const
{
	out->clear();
	if ((e.flags & 1) || (e.method != 0 && e.method != 8) || e.size > kZipMaxEntry || e.compressedSize > kZipMaxEntry) {
		return false;
	}
	File file(m_path);
	uint64_t data = 0;
	if (file.h == INVALID_HANDLE_VALUE || !LocalData(e, file.h, &data)) {
		return false;
	}
	bool ok;
	if (e.method == 0) {
		out->resize(e.size);
		ok = e.compressedSize == e.size && ReadAt(file.h, data, e.size, out->data());
	}
	else {
		Bytes packed(e.compressedSize);
		ok = ReadAt(file.h, data, packed.size(), packed.data()) && Inflate(packed.data(), packed.size(), e.size, out);
	}
	if (!ok || Crc32(out->data(), out->size()) != e.crc) {
		out->clear();
		return false;
	}
	return true;
}

bool Zip::Verify(bool contents, uint64_t maxTotal, std::string* why) const
{
	auto fail = [why](const std::string& what) {
		if (why) {
			*why = what;
		}
		return false;
	};
	File file(m_path);
	if (file.h == INVALID_HANDLE_VALUE) {
		return fail("cannot open the archive");
	}
	std::set<std::string> names;
	uint64_t total = 0;
	for (const ZipEntry& e : m_entries) {
		std::string lower = e.name;
		for (char& c : lower) {
			c = Lower(c);
		}
		if (!names.insert(lower).second) {
			return fail("\"" + e.name + "\" is in the archive twice");
		}
		if (e.flags & 1) {
			return fail("\"" + e.name + "\" is encrypted");
		}
		if (e.method != 0 && e.method != 8) {
			return fail("\"" + e.name + "\" uses an unsupported compression method");
		}
		if (e.size > kZipMaxEntry || e.compressedSize > kZipMaxEntry || (e.method == 0 && e.size != e.compressedSize)) {
			return fail("\"" + e.name + "\" has an impossible size");
		}
		total += e.size;
		if (total > maxTotal) {
			return fail("the archive unpacks to more than the limit");
		}
		uint64_t at = 0;
		if (!LocalData(e, file.h, &at)) {
			return fail("\"" + e.name + "\" is not where the archive's directory says");
		}
	}
	if (contents) {
		for (const ZipEntry& e : m_entries) {
			Bytes data;
			if (!Read(e, &data)) {
				return fail("\"" + e.name + "\" is damaged (its checksum doesn't match)");
			}
		}
	}
	return true;
}

bool ArcRead(const Bytes& f, std::vector<ArcEntry>* out, bool keepPacked)
{
	out->clear();
	if (f.size() < 8 || memcmp(f.data(), "ARC\0", 4) != 0 || U16(&f[4]) != 8) {
		return false;
	}
	uint32_t count = U16(&f[6]);
	for (uint32_t i = 0; i < count; i++) {
		size_t at = 8 + 80 * (size_t)i;
		if (at + 80 > f.size()) {
			return false;
		}
		const uint8_t* h = &f[at];
		ArcEntry e;
		e.name.assign((const char*)h, strnlen((const char*)h, 64));
		e.classHash = U32(h + 64);
		uint32_t stored = U32(h + 68), sizeField = U32(h + 72), offset = U32(h + 76);
		uint32_t size = sizeField & 0x1fffffff;
		e.flags = sizeField >> 29;
		// in 64 bits: offset + stored wraps a 32-bit size_t, and the check would pass for data outside the file
		if ((uint64_t)offset + stored > f.size() || size > kArcMaxEntry || stored > kArcMaxEntry) {
			return false;
		}
		const uint8_t* src = &f[offset];
		if (stored != size || (stored >= 2 && src[0] == 0x78)) {
			// zlib stream: 2-byte header, raw deflate, adler32
			if (stored < 2 || !Inflate(src + 2, stored - 2, size, &e.data)) {
				return false;
			}
		}
		else {
			e.data.assign(src, src + stored);
		}
		if (keepPacked) {
			e.packed.assign(src, src + stored);
		}
		out->push_back(std::move(e));
	}
	return true;
}

bool ArcSafeName(const std::string& name)
{
	if (name.empty() || name.size() >= 64 || name[0] == '\\' || name[0] == '/') {
		return false;
	}
	size_t start = 0;
	for (size_t i = 0; i <= name.size(); i++) {
		char c = i < name.size() ? name[i] : '\\';
		if (i < name.size() && (c < 0x20 || c > 0x7e || c == ':' || c == '/')) {
			return false;
		}
		if (c == '\\') {
			std::string part = name.substr(start, i - start);
			if (part.empty() || part == "." || part == "..") {
				return false;
			}
			start = i + 1;
		}
	}
	return true;
}

namespace {

size_t ArcStreamSize(const ArcEntry& e)
{
	if (!e.packed.empty()) {
		return e.packed.size();
	}
	return 2 + 5 * (e.data.empty() ? 1 : (e.data.size() + 65534) / 65535) + e.data.size() + 4;
}

size_t ArcStart(const std::vector<ArcEntry>& entries)
{
	size_t head = 8 + 80 * entries.size();
	return entries.empty() ? head : (head + 0x7fff) / 0x8000 * 0x8000;
}

// The archive in order, piece by piece: each entry as a zlib stream of stored blocks (no compression).
bool ArcEmit(const std::vector<ArcEntry>& entries, const std::function<bool(const uint8_t*, size_t)>& put)
{
	Bytes head = {'A', 'R', 'C', 0, 8, 0, (uint8_t)entries.size(), (uint8_t)(entries.size() >> 8)};
	size_t offset = ArcStart(entries);
	for (const ArcEntry& e : entries) {
		char name[64] = {};
		strncpy(name, e.name.c_str(), 63);
		head.insert(head.end(), name, name + 64);
		Put32(head, e.classHash);
		Put32(head, (uint32_t)ArcStreamSize(e));
		Put32(head, (uint32_t)e.data.size() | e.flags << 29);
		Put32(head, (uint32_t)offset);
		offset += ArcStreamSize(e);
	}
	head.resize(ArcStart(entries));
	if (!put(head.data(), head.size())) {
		return false;
	}
	for (const ArcEntry& e : entries) {
		if (!e.packed.empty()) {
			if (!put(e.packed.data(), e.packed.size())) {
				return false;
			}
			continue;
		}
		const uint8_t zlib[2] = {0x78, 0x01};
		if (!put(zlib, 2)) {
			return false;
		}
		size_t at = 0;
		do {
			size_t n = e.data.size() - at < 65535 ? e.data.size() - at : 65535;
			const uint8_t block[5] = {(uint8_t)(at + n == e.data.size()), (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)~n, (uint8_t)(~n >> 8)};
			if (!put(block, 5) || (n && !put(e.data.data() + at, n))) {
				return false;
			}
			at += n;
		} while (at < e.data.size());
		uint32_t a = 1, b = 0;
		for (uint8_t c : e.data) {
			a = (a + c) % 65521;
			b = (b + a) % 65521;
		}
		const uint8_t adler[4] = {(uint8_t)(b >> 8), (uint8_t)b, (uint8_t)(a >> 8), (uint8_t)a};
		if (!put(adler, 4)) {
			return false;
		}
	}
	return true;
}

}

Bytes ArcWrite(const std::vector<ArcEntry>& entries)
{
	size_t total = ArcStart(entries);
	for (const ArcEntry& e : entries) {
		total += ArcStreamSize(e);
	}
	Bytes out;
	out.reserve(total);
	ArcEmit(entries, [&](const uint8_t* p, size_t n) {
		out.insert(out.end(), p, p + n);
		return true;
	});
	return out;
}

// As WriteWholeFile(path, ArcWrite(entries)), without the whole archive in memory: a map's scenery archive is 60+ MB,
// and a 32-bit game on Windows may have no free block that big.
bool ArcWriteFile(const std::wstring& path, const std::vector<ArcEntry>& entries)
{
	for (size_t i = 3; i < path.size(); i++) {
		if (path[i] == L'\\' || path[i] == L'/') {
			CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
		}
	}
	std::wstring temp = path + L".tmp";
	HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return false;
	}
	Bytes buffer;
	buffer.reserve(1 << 20);
	auto flush = [&]() {
		DWORD wrote = 0;
		bool ok = buffer.empty() || (WriteFile(file, buffer.data(), (DWORD)buffer.size(), &wrote, nullptr) && wrote == buffer.size());
		buffer.clear();
		return ok;
	};
	bool ok = ArcEmit(entries, [&](const uint8_t* p, size_t n) {
		while (n) {
			size_t take = std::min(n, buffer.capacity() - buffer.size());
			buffer.insert(buffer.end(), p, p + take);
			p += take, n -= take;
			if (buffer.size() == buffer.capacity() && !flush()) {
				return false;
			}
		}
		return true;
	}) && flush();
	CloseHandle(file);
	return ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

uint32_t ClassHash(const char* name)
{
	uint32_t crc = 0xffffffff;
	for (const char* p = name; *p; p++) {
		crc ^= (uint8_t)*p;
		for (int k = 0; k < 8; k++) {
			crc = crc & 1 ? (crc >> 1) ^ 0xedb88320 : crc >> 1;
		}
	}
	// zlib's crc32 is ~crc; the game stores crc32 ^ ~0, i.e. this register value.
	return crc & 0x7fffffff;
}

bool MessageSet(Bytes* file, uint32_t index, const std::string& text)
{
	Bytes& f = *file;
	if (f.size() < 12 || memcmp(f.data(), "MES\0", 4) != 0) {
		return false;
	}
	size_t at = 12 + (size_t)U32(&f[8]) + 1;
	Bytes out(f.begin(), f.begin() + at);
	bool changed = false;
	while (at + 8 <= f.size()) {
		uint32_t count = U32(&f[at + 4]);
		out.insert(out.end(), f.begin() + at, f.begin() + at + 8);
		at += 8;
		for (uint32_t i = 0; i < count; i++) {
			if (at + 4 > f.size()) {
				return false;
			}
			uint32_t length = U32(&f[at]);
			if (at + 4 + length + 1 > f.size()) {
				return false;
			}
			if (i == index) {
				Put32(out, (uint32_t)text.size());
				out.insert(out.end(), text.begin(), text.end());
				out.push_back(0);
				changed = true;
			}
			else {
				out.insert(out.end(), f.begin() + at, f.begin() + at + 4 + length + 1);
			}
			at += 4 + length + 1;
		}
	}
	if (changed) {
		f.swap(out);
	}
	return changed;
}

int Renumber(uint8_t* data, size_t size, int from, int to)
{
	static const char* const kPrefixes[] = {"area_online_", "rader_map_7_"};
	char fromDigits[2] = {(char)('0' + from / 10), (char)('0' + from % 10)};
	char toDigits[2] = {(char)('0' + to / 10), (char)('0' + to % 10)};
	int count = 0;
	for (const char* prefix : kPrefixes) {
		size_t n = strlen(prefix);
		for (size_t i = 0; i + n + 2 <= size; i++) {
			if (Lower((char)data[i]) != prefix[0]) {
				continue;
			}
			size_t k = 1;
			while (k < n && Lower((char)data[i + k]) == prefix[k]) {
				k++;
			}
			if (k == n && data[i + n] == (uint8_t)fromDigits[0] && data[i + n + 1] == (uint8_t)fromDigits[1]) {
				data[i + n] = (uint8_t)toDigits[0];
				data[i + n + 1] = (uint8_t)toDigits[1];
				count++;
				i += n + 1;
			}
		}
	}
	return count;
}

std::string RenumberName(const std::string& name, int from, int to)
{
	std::string out = name;
	Renumber((uint8_t*)&out[0], out.size(), from, to);
	return out;
}

}
