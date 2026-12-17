// File formats the mod loader reads and writes: .zip packages, MT Framework ARC archives and
// rFlashMessage text tables. Lost Planet 2 specific, used by packages.cpp.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

namespace xls::mods {

using Bytes = std::vector<uint8_t>;

bool ReadWholeFile(const std::wstring& path, Bytes* out);
bool WriteWholeFile(const std::wstring& path, const Bytes& data); // creates parent folders
// ModCache names of downloads: <type>_<name>_<hash>, the name made safe for a file name (40 characters at most).
std::wstring CacheName(const char* type, const std::string& name, const std::string& hash);
// The hash of a cache name (its last "_" part), or the whole name (older builds named them by the hash alone).
std::string CacheNameHash(const std::wstring& name);

// zlib's crc32 (the one .zip entries carry), table driven.
uint32_t Crc32(const uint8_t* data, size_t size, uint32_t crc = 0);

// Stored and deflated entries of a .zip (no zip64, no encryption). Open reads the central directory only; Read
// reads an entry from the file and checks it against its crc32 (a damaged or altered entry is refused).
struct ZipEntry {
	std::string name; // '/' separated, as stored
	uint32_t method;
	uint32_t compressedSize;
	uint32_t size;
	uint32_t localHeader;
	uint32_t crc = 0;
	uint16_t flags = 0; // general purpose bits (bit 0: encrypted)
};
// The most a single entry may hold (packed or unpacked): Read refuses more instead of trying to allocate it (a
// 32-bit process, and an entry's sizes are whatever the file says).
const uint32_t kZipMaxEntry = 512u << 20;
class Zip {
public:
	bool Open(const std::wstring& path);
	const std::vector<ZipEntry>& Entries() const { return m_entries; }
	bool Read(const ZipEntry& entry, Bytes* out) const;
	const ZipEntry* Find(const std::string& name) const; // case-insensitive
	// The whole archive checked before anything in it is used: every entry stored or deflated, not encrypted, within
	// kZipMaxEntry, inside the file with a matching local header, no two with the same name (any case), maxTotal
	// unpacked bytes at most; with contents, every entry also read and its crc32 checked. why: the first problem.
	bool Verify(bool contents, uint64_t maxTotal, std::string* why) const;

private:
	bool LocalData(const ZipEntry& e, void* file, uint64_t* at) const;
	std::wstring m_path;
	uint64_t m_size = 0;
	std::vector<ZipEntry> m_entries;
};

// ARC v8: 'ARC\0' u16 8 u16 count, count x {char name[64], u32 class hash, u32 stored size,
// u32 size | flags << 29, u32 offset}, data from the next 0x8000 boundary, entries zlib streams.
struct ArcEntry {
	std::string name; // '\' separated
	uint32_t classHash;
	uint32_t flags; // top 3 bits of the size field
	Bytes data;     // uncompressed
	Bytes packed;   // with ArcRead(keepPacked): the entry's stream as read, written back as is (clear it when changing data)
};
bool ArcRead(const Bytes& file, std::vector<ArcEntry>* out, bool keepPacked = false);
// The most one ARC entry may unpack to (the size field allows 512 MB): ArcRead refuses an archive with a larger one.
const uint32_t kArcMaxEntry = 256u << 20;
// An ARC entry name from someone else's file: printable ASCII, '\' separated, relative, no "." / ".." parts.
bool ArcSafeName(const std::string& name);
// Writes every entry as a zlib stream of stored blocks, which the game's inflate reads like any other; an entry with
// `packed` is written as those bytes (Capcom's own compression kept).
Bytes ArcWrite(const std::vector<ArcEntry>& entries);
bool ArcWriteFile(const std::wstring& path, const std::vector<ArcEntry>& entries); // the same, written as it goes (creates parent folders)
uint32_t ClassHash(const char* className); // crc32 ^ ~0, low 31 bits

// rFlashMessage: 'MES\0' u32 12 u32 nameLength name\0, then blocks to the end of the file:
// u32 language, u32 count, count x {u32 length, UTF-8 text, \0}. Sets message index in every block.
bool MessageSet(Bytes* file, uint32_t index, const std::string& text);

// Replaces the two-digit map number after each prefix (any case), e.g. Area_ONLINE_00 -> _13,
// in place. Returns the number of replacements.
int Renumber(uint8_t* data, size_t size, int from, int to);
std::string RenumberName(const std::string& name, int from, int to);

}
