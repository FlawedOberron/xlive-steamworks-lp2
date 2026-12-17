// Fuzz harness for the file formats Recolonised accepts from other players and from downloaded content:
// a map package zip (and the .arc archives and map.json inside it) and a part set's lpc.json. It mutates the
// seed files in tests/fuzz/corpus and feeds the result to the real parsers, watching for a crash.
//
// Built with the same 32-bit MinGW toolchain as the DLL and run under Wine (see run.sh). It links only the
// parser translation units, so it exercises the shipped code unchanged, not a copy. The part/model readers in
// mods/parts.cpp are not here yet: that file pulls in the whole mod runtime and does not link on its own (see
// README.md, "Not covered yet").
//
// Deterministic: the same seed base replays the same inputs, so a crash reproduces. Before every parse the
// current input is written to <crashdir>/_current.bin, and a crash (access violation, or a stack overflow the
// vectored handler cannot catch) is left there for ReproduceCrash in run.sh.
#include "core/json.h"
#include "core/utils.h"
#include "mods/package.h"
#include "mods/unpack.h"

#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <string>
#include <vector>

using namespace xls;
using namespace xls::mods;

namespace {

uint32_t g_state = 1;
uint32_t Rand()
{
	g_state ^= g_state << 13;
	g_state ^= g_state >> 17;
	g_state ^= g_state << 5;
	return g_state;
}

std::wstring g_crashDir;
std::vector<uint8_t> g_current; // the input being parsed right now
const char* g_target = "";
uint64_t g_round = 0;

std::wstring TmpPath(const wchar_t* leaf)
{
	return g_crashDir + L"\\" + leaf;
}

void WriteBytes(const std::wstring& path, const uint8_t* data, size_t size)
{
	HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	DWORD wrote = 0;
	if (size) {
		WriteFile(h, data, (DWORD)size, &wrote, nullptr);
	}
	CloseHandle(h);
}

// Record the input about to be parsed, so even an uncatchable crash leaves a reproducer on disk.
void MarkCurrent(const char* target, const std::vector<uint8_t>& input)
{
	g_target = target;
	g_current = input;
	WriteBytes(TmpPath(L"_current.bin"), input.data(), input.size());
	char note[256];
	int n = snprintf(note, sizeof(note), "round %llu target %s size %zu seed_state %u",
	                 (unsigned long long)g_round, target, input.size(), g_state);
	WriteBytes(TmpPath(L"_current.txt"), (const uint8_t*)note, n > 0 ? (size_t)n : 0);
}

LONG WINAPI OnException(EXCEPTION_POINTERS* ep)
{
	DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
	if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ARRAY_BOUNDS_EXCEEDED &&
	    code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW &&
	    code != EXCEPTION_ILLEGAL_INSTRUCTION) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	WriteBytes(TmpPath(L"crash.bin"), g_current.data(), g_current.size());
	fprintf(stderr, "\nCRASH: exception 0x%08lx parsing %s at round %llu (%zu bytes) -> saved crash.bin\n",
	        (unsigned long)code, g_target, (unsigned long long)g_round, g_current.size());
	fflush(stderr);
	_exit(99);
	return EXCEPTION_EXECUTE_HANDLER;
}

std::vector<uint8_t> ReadWhole(const std::string& path)
{
	std::vector<uint8_t> b;
	FILE* f = fopen(path.c_str(), "rb");
	if (!f) {
		return b;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (n > 0) {
		b.resize((size_t)n);
		if (fread(b.data(), 1, b.size(), f) != b.size()) {
			b.clear();
		}
	}
	fclose(f);
	return b;
}

// A handful of mutations per round: flip bits, write awkward 32-bit values (sizes, offsets, counts that overflow
// or go negative), truncate, grow. headBias steers most edits at the header, where lengths and counts live.
void Mutate(std::vector<uint8_t>& b, size_t headBias)
{
	if (b.empty()) {
		b.push_back(0);
	}
	int edits = 1 + Rand() % 6;
	while (edits-- && !b.empty()) {
		size_t at = (Rand() % 3) ? (Rand() % (b.size() < headBias ? b.size() : headBias)) : (Rand() % b.size());
		switch (Rand() % 6) {
		case 0:
			b[at] = (uint8_t)Rand();
			break;
		case 1:
			b[at] ^= (uint8_t)(1 << (Rand() % 8));
			break;
		case 2:
			if (at + 4 <= b.size()) {
				static const uint32_t v[] = {0xffffffff, 0x80000000, 0x7fffffff, 0xffffff00, 0x04000001, 0, 0xfffffffc, 0x10000000};
				uint32_t pick = v[Rand() % (sizeof(v) / sizeof(v[0]))];
				memcpy(&b[at], &pick, 4);
			}
			break;
		case 3:
			if (b.size() > 1) {
				b.resize(1 + Rand() % b.size()); // truncate
			}
			break;
		case 4:
			// A long run of one structural byte: reaches deep nesting (the JSON recursion-depth bug),
			// long strings/numbers, and huge repeat counts a generic bit-flip almost never builds.
			if (b.size() < (4u << 20)) {
				static const uint8_t s[] = {'[', '{', '"', '\\', ']', '}', 'A', '0', '9', 0xff, 0x00};
				uint8_t c = s[Rand() % sizeof(s)];
				size_t run = 1 + Rand() % 131072;
				b.insert(b.begin() + at, run, c);
			}
			break;
		default:
			if (b.size() < (16u << 20)) {
				b.insert(b.begin() + at, (uint8_t)Rand()); // grow
			}
		}
	}
}

// Targets. Each takes a (possibly mangled) buffer and runs one real parser.

void RunJson(const std::vector<uint8_t>& b)
{
	MarkCurrent("json", b);
	Json j;
	std::string err;
	Json::Parse(std::string(b.begin(), b.end()), j, &err);
}

void RunArc(const std::vector<uint8_t>& b)
{
	MarkCurrent("arc", b);
	std::vector<ArcEntry> entries;
	if (ArcRead(b, &entries, (Rand() & 1) != 0)) {
		for (const ArcEntry& e : entries) {
			ArcSafeName(e.name);
		}
	}
}

void RunMapZip(const std::vector<uint8_t>& b)
{
	MarkCurrent("mapzip", b);
	std::wstring path = TmpPath(L"_fuzz.zip");
	WriteBytes(path, b.data(), b.size());
	Zip zip;
	if (!zip.Open(path)) {
		return;
	}
	std::string why;
	// contents = true: reads every entry, checks crc32, inflates, and validates the .arc and thumbnail inside
	ValidateMapPackage(zip, true, &why);
}

}

int main(int argc, char** argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: fuzz <iterations> <seed_base> <corpus_dir> <crash_dir>\n");
		return 2;
	}
	long iters = atol(argv[1]);
	uint32_t seedBase = (uint32_t)strtoul(argv[2], nullptr, 10);
	std::string corpus = argv[3];
	g_crashDir = Utf8ToWide(argv[4]);
	AddVectoredExceptionHandler(1, OnException);

	std::vector<uint8_t> mapJson = ReadWhole(corpus + "/map.json");
	std::vector<uint8_t> lpcJson = ReadWhole(corpus + "/lpc.json");
	std::vector<uint8_t> arc = ReadWhole(corpus + "/sample.arc");
	std::vector<uint8_t> mapZip = ReadWhole(corpus + "/map.zip");
	if (mapJson.empty() || arc.empty() || mapZip.empty()) {
		fprintf(stderr, "could not read the seeds in %s\n", corpus.c_str());
		return 2;
	}

	// The seeds must parse cleanly: a fuzzer that starts from a rejected input tests little.
	{
		Json j;
		std::string e, why;
		bool jsonOk = Json::Parse(std::string(mapJson.begin(), mapJson.end()), j, &e);
		std::vector<ArcEntry> ents;
		bool arcOk = ArcRead(arc, &ents);
		std::wstring zp = TmpPath(L"_seed.zip");
		WriteBytes(zp, mapZip.data(), mapZip.size());
		Zip zip;
		bool zipOk = zip.Open(zp) && ValidateMapPackage(zip, true, &why);
		printf("seeds: map.json %s, sample.arc %s, map.zip %s%s%s\n", jsonOk ? "ok" : "BAD", arcOk ? "ok" : "BAD",
		       zipOk ? "ok" : "BAD", zipOk ? "" : " (", zipOk ? "" : why.c_str());
		if (!jsonOk || !arcOk || !zipOk) {
			return 2;
		}
	}

	long accepted = 0;
	for (long i = 0; i < iters; i++) {
		g_round = (uint64_t)i;
		g_state = seedBase + (uint32_t)i * 2654435761u + 1; // each round independent and reproducible
		int pick = Rand() % 5;
		if (pick == 0) {
			std::vector<uint8_t> b = mapJson;
			Mutate(b, b.size());
			RunJson(b);
		} else if (pick == 1) {
			std::vector<uint8_t> b = lpcJson.empty() ? mapJson : lpcJson;
			Mutate(b, b.size());
			RunJson(b);
		} else if (pick == 2) {
			std::vector<uint8_t> b = arc;
			Mutate(b, 8 + 80 * 4);
			RunArc(b);
		} else {
			std::vector<uint8_t> b = mapZip;
			Mutate(b, b.size()); // a small zip: mutate anywhere
			RunMapZip(b);
		}
		accepted++;
		if ((i & 0x3fff) == 0 && i) {
			printf("  %ld rounds, no crash\n", i);
			fflush(stdout);
		}
	}
	// tidy the scratch files
	DeleteFileW(TmpPath(L"_fuzz.zip").c_str());
	DeleteFileW(TmpPath(L"_seed.zip").c_str());
	DeleteFileW(TmpPath(L"_current.bin").c_str());
	DeleteFileW(TmpPath(L"_current.txt").c_str());
	printf("done: %ld rounds, no crash (seed base %u)\n", accepted, seedBase);
	return 0;
}
