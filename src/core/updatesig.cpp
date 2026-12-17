#include "core/updatesig.h"

#include "core/update_key.h"

#include "third-party/monocypher/monocypher-ed25519.h"

#include <string.h>

namespace xls::updatesig {

namespace {

const char kFormat[] = "lp2-recolonised-update 1";
const size_t kMaxManifest = 4096;
const char* const kFiles[] = {"xlive.dll", "xlive_relay.exe"}; // what an update may replace, nothing else

bool Fail(std::string* why, const char* what)
{
	if (why) {
		*why = what;
	}
	return false;
}

int Hex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// "test-2026-12-17", "test-2026-12-17b": lowercase letters, digits and '-' only.
bool TagOk(const std::string& tag)
{
	if (tag.empty() || tag.size() > 40) {
		return false;
	}
	for (char c : tag) {
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
			return false;
		}
	}
	return true;
}

bool ParseFile(const std::string& line, File* f)
{
	// "file <name> <size> <128 hex>"
	size_t a = line.find(' ', 5), b = a == std::string::npos ? a : line.find(' ', a + 1);
	if (line.compare(0, 5, "file ") != 0 || a == std::string::npos || b == std::string::npos) {
		return false;
	}
	f->name = line.substr(5, a - 5);
	std::string size = line.substr(a + 1, b - a - 1), hash = line.substr(b + 1);
	if (size.empty() || size.size() > 10 || hash.size() != 128) {
		return false;
	}
	f->size = 0;
	for (char c : size) {
		if (c < '0' || c > '9') {
			return false;
		}
		f->size = f->size * 10 + (uint64_t)(c - '0');
	}
	for (size_t i = 0; i < 64; i++) {
		int hi = Hex(hash[2 * i]), lo = Hex(hash[2 * i + 1]);
		if (hi < 0 || lo < 0) {
			return false;
		}
		f->sha512[i] = (uint8_t)(hi << 4 | lo);
	}
	bool known = false;
	for (const char* name : kFiles) {
		known |= f->name == name;
	}
	return known;
}

bool Parse(const std::string& text, Manifest* out, std::string* why)
{
	out->tag.clear();
	out->files.clear();
	std::vector<std::string> lines;
	size_t at = 0;
	while (at < text.size()) {
		size_t end = text.find('\n', at);
		if (end == std::string::npos) {
			return Fail(why, "the manifest's last line has no line end");
		}
		lines.push_back(text.substr(at, end - at));
		at = end + 1;
	}
	if (lines.size() < 3 || lines[0] != kFormat) {
		return Fail(why, "not an update manifest this build reads");
	}
	if (lines[1].compare(0, 4, "tag ") != 0 || !TagOk(lines[1].substr(4))) {
		return Fail(why, "the manifest's tag line is malformed");
	}
	out->tag = lines[1].substr(4);
	for (size_t i = 2; i < lines.size(); i++) {
		File f;
		if (!ParseFile(lines[i], &f)) {
			return Fail(why, "a manifest file line is malformed or names a file updates may not replace");
		}
		if (out->Find(f.name)) {
			return Fail(why, "the manifest lists a file twice");
		}
		out->files.push_back(f);
	}
	return true;
}

}

const File* Manifest::Find(const std::string& name) const
{
	for (const File& f : files) {
		if (f.name == name) {
			return &f;
		}
	}
	return nullptr;
}

bool HasKey()
{
	for (uint8_t b : kUpdatePublicKey) {
		if (b) {
			return true;
		}
	}
	return false;
}

bool VerifyWithKey(const uint8_t publicKey[32], const std::string& manifest, const std::vector<uint8_t>& signature, Manifest* out,
                   std::string* why)
{
	if (manifest.empty() || manifest.size() > kMaxManifest) {
		return Fail(why, "the manifest is missing or too large");
	}
	if (signature.size() != 64) {
		return Fail(why, "the signature is missing or not 64 bytes");
	}
	// the signature first: nothing in an unsigned manifest is looked at
	if (crypto_ed25519_check(signature.data(), publicKey, (const uint8_t*)manifest.data(), manifest.size()) != 0) {
		return Fail(why, "the signature is not the release key's (altered, or not an official release)");
	}
	return Parse(manifest, out, why);
}

bool Verify(const std::string& manifest, const std::vector<uint8_t>& signature, Manifest* out, std::string* why)
{
	if (!HasKey()) {
		return Fail(why, "this build has no release key, so it installs no updates");
	}
	return VerifyWithKey(kUpdatePublicKey, manifest, signature, out, why);
}

void Sha512(const uint8_t* data, size_t size, uint8_t out[64])
{
	crypto_sha512(out, data, size);
}

bool Matches(const File& file, const std::vector<uint8_t>& bytes)
{
	if (bytes.size() != file.size) {
		return false;
	}
	uint8_t hash[64];
	Sha512(bytes.data(), bytes.size(), hash);
	uint8_t diff = 0;
	for (int i = 0; i < 64; i++) {
		diff |= (uint8_t)(hash[i] ^ file.sha512[i]);
	}
	return diff == 0;
}

}
