// Signed updates: what the self-updater (core/update.cpp) installs must be signed by the release key, wherever the
// zip came from (GitHub today; a copy passed on by anyone else is checked the same way).
//
// A release zip carries update.manifest and update.sig (release/make.sh writes them):
//   lp2-recolonised-update 1
//   tag test-2026-12-17
//   file xlive.dll <bytes> <sha-512, 128 lowercase hex digits>
//   file xlive_relay.exe <bytes> <sha-512>
// update.sig is the 64-byte Ed25519 signature (RFC 8032, as OpenSSL makes it) of update.manifest's exact bytes.
// The public key is compiled in (core/update_key.h, from release/keygen.sh); the private key never leaves the
// release machine, so having the source or the GitHub repository isn't enough to make an update this build accepts.
// The signed tag is what the updater compares with its own, so an older signed release can't be passed off as new.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

namespace xls::updatesig {

struct File {
	std::string name;    // xlive.dll or xlive_relay.exe
	uint64_t size = 0;
	uint8_t sha512[64] = {};
};

struct Manifest {
	std::string tag;
	std::vector<File> files;
	const File* Find(const std::string& name) const;
};

// Whether this build carries a release key at all (a build without one installs no update).
bool HasKey();

// update.manifest's text and update.sig's bytes -> the manifest, if the signature is the release key's and the text
// is exactly in the format above. why: what failed.
bool Verify(const std::string& manifest, const std::vector<uint8_t>& signature, Manifest* out, std::string* why);

// The same check against a given key (tests).
bool VerifyWithKey(const uint8_t publicKey[32], const std::string& manifest, const std::vector<uint8_t>& signature, Manifest* out,
                   std::string* why);

void Sha512(const uint8_t* data, size_t size, uint8_t out[64]);

// A file of the release: its size and SHA-512 are the manifest's.
bool Matches(const File& file, const std::vector<uint8_t>& bytes);

}
