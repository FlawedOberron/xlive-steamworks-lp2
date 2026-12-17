// Native AddressSanitizer / UBSan fuzzer for the JSON reader. core/json.cpp is portable (no Windows headers),
// so it builds on Linux with the sanitizers, which catch out-of-bounds reads and undefined behaviour that a
// bare crash under Wine would miss. The Wine harness (fuzz.cpp) covers the archive and zip readers, which pull
// in Windows file APIs; this one adds memory-level checking for the one reader that compiles natively.
//
// Build/run via run.sh (it skips this when libasan/libubsan are not installed).
#include "core/json.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>

using namespace xls;

static uint32_t g_state = 1;
static uint32_t Rand()
{
	g_state ^= g_state << 13;
	g_state ^= g_state >> 17;
	g_state ^= g_state << 5;
	return g_state;
}

static std::vector<uint8_t> ReadWhole(const std::string& path)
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

int main(int argc, char** argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: fuzz_json_native <iterations> <seed_base> <seed_file>\n");
		return 2;
	}
	long iters = atol(argv[1]);
	uint32_t seedBase = (uint32_t)strtoul(argv[2], nullptr, 10);
	std::vector<uint8_t> seed = ReadWhole(argv[3]);
	if (seed.empty()) {
		fprintf(stderr, "could not read seed %s\n", argv[3]);
		return 2;
	}
	for (long i = 0; i < iters; i++) {
		g_state = seedBase + (uint32_t)i * 2654435761u + 1;
		std::vector<uint8_t> b = seed;
		int edits = 1 + Rand() % 8;
		while (edits-- && !b.empty()) {
			size_t at = Rand() % b.size();
			switch (Rand() % 4) {
			case 0:
				b[at] = (uint8_t)Rand();
				break;
			case 1:
				// a long run of one byte: deep nesting, long strings, deep numbers
				{
					uint8_t c = "{}[]\"\\0123456789eE.+-"[Rand() % 20];
					size_t run = Rand() % 131072;
					b.insert(b.begin() + at, run, c);
				}
				break;
			case 2:
				if (b.size() > 1) {
					b.resize(1 + Rand() % b.size());
				}
				break;
			default:
				b[at] ^= (uint8_t)(1 << (Rand() % 8));
			}
		}
		Json j;
		std::string err;
		Json::Parse(std::string(b.begin(), b.end()), j, &err);
	}
	printf("done: %ld rounds, no sanitizer report (seed base %u)\n", iters, seedBase);
	return 0;
}
