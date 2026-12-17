// Readers for untrusted content another player sends us: a character model (rModel) and a part bundle (LPCB).
// Split out of mods/parts.cpp so they can be built and fuzzed on their own (tests/fuzz); parts.cpp includes this
// and calls them as before. The map-zip and .arc readers live in mods/package.h and mods/unpack.h.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

#include "mods/package.h" // Bytes, ArcEntry
#include "mods/parts.h"   // MaterialOverride

namespace xls::mods {

// --- rModel (a model from another player; BuildLpcEntries / PatchMaterials / MoveWeaponMount write into it) ---

// An rModel whose bone, texture-name and material tables lie inside the file (checked in 64 bits).
bool IsModel(const Bytes& b);
int ChainColMissingJoint(const Bytes& col, const Bytes& model);
bool MoveWeaponMount(Bytes* model, const float xyz[3]);
bool BuildLpcEntries(const std::string& base, const Bytes& modelIn, const std::vector<ArcEntry>& textures,
                     const std::string& tmpl, const std::string& colourName, std::vector<ArcEntry>* archive);
bool PatchMaterials(Bytes* model, const std::vector<MaterialOverride>& overrides, int colour);

// --- part bundle (LPCB) ---

bool BundleNameSafe(const std::string& name);
// Parses and checks the whole bundle, then writes its files into dir (see the definition for the rules).
bool UnpackBundle(const Bytes& b, const std::wstring& dir);

}
