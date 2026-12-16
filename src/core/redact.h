// Log scrubbing: players post their logs on GitHub, so a log line must not carry who they (or the players they met)
// are, or where they are. Every line goes through Scrub() before it is written (core/log.cpp, relay/main.cpp):
//   - Steam ids (decimal, or 16 hex digits either byte order), XUIDs (0x0009000<account>) and the account inside an
//     XNADDR's fake MAC (02 53 <account LE>) -> "user-xxxxxx", the same tag for one account in all its forms;
//     lobby / other Steam ids -> "lobby-xxxxxx" / "steam-xxxxxx";
//   - IPv4 addresses (real ones and the 10.x aliases made from account ids) -> "ip-xxxxxx" (127.x and 0.0.0.0 kept);
//   - names registered with AddName (persona names, gamertags, old GFWL save folders) -> "name-xxxxxx";
//   - the Windows user folder -> %USERPROFILE%, and a Linux /home/<user> -> /home/<user>.
// Tags are a salted hash with a salt made fresh each run: one log stays readable (the same player is the same tag
// throughout) but a tag can't be looked up, nor matched between two runs' logs.
#pragma once

#include <windows.h>

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace xls::redact {

struct State {
	State();
	uint64_t salt = 0;
	std::string profile; // the Windows user folder (USERPROFILE), compared without case
	std::vector<std::pair<std::string, std::string>> names; // name -> its tag, longest first
	std::mutex mutex;
};

inline uint64_t Mix(uint64_t x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}

// Built in place: State holds a mutex, so it can't be returned from a lambda by value.
inline State::State()
{
	LARGE_INTEGER counter = {};
	QueryPerformanceCounter(&counter);
	FILETIME now = {};
	GetSystemTimeAsFileTime(&now);
	salt = Mix((uint64_t)counter.QuadPart ^ Mix(((uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime) ^
	           ((uint64_t)GetCurrentProcessId() << 32) ^ (uint64_t)(uintptr_t)&counter ^ GetTickCount64()));
	char path[MAX_PATH] = {};
	DWORD n = GetEnvironmentVariableA("USERPROFILE", path, sizeof(path));
	if (n > 3 && n < sizeof(path)) {
		profile = path;
	}
}

inline State& Get()
{
	static State s;
	return s;
}

inline std::string Tag(const char* kind, const void* data, size_t size)
{
	uint64_t h = 14695981039346656037ull ^ Get().salt;
	for (const char* k = kind; *k; k++) {
		h = (h ^ (uint8_t)*k) * 1099511628211ull;
	}
	for (size_t i = 0; i < size; i++) {
		h = (h ^ ((const uint8_t*)data)[i]) * 1099511628211ull;
	}
	char text[32];
	snprintf(text, sizeof(text), "%s-%06x", kind, (unsigned)(Mix(h) & 0xFFFFFF));
	return text;
}

inline std::string UserTag(uint32_t account)
{
	return Tag("user", &account, sizeof(account));
}

// A Steam id in the public universe: its tag, else empty.
inline std::string SteamIdTag(uint64_t v)
{
	if ((v >> 56) != 1 || (uint32_t)v == 0) {
		return std::string();
	}
	unsigned type = (unsigned)(v >> 52) & 0xF;
	if (type == 1) {
		return UserTag((uint32_t)v);
	}
	if (type == 8) {
		return Tag("lobby", &v, sizeof(v));
	}
	if (type >= 2 && type <= 7) {
		return Tag("steam", &v, sizeof(v));
	}
	return std::string();
}

inline bool IsHex(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline uint64_t ParseHex(const char* p, size_t n)
{
	uint64_t v = 0;
	for (size_t i = 0; i < n; i++) {
		char c = p[i];
		v = v << 4 | (uint64_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
	}
	return v;
}

inline uint64_t SwapBytes(uint64_t v)
{
	uint64_t r = 0;
	for (int i = 0; i < 8; i++) {
		r = r << 8 | ((v >> (i * 8)) & 0xFF);
	}
	return r;
}

// 16 hex digits: a Steam id (either byte order) or a XUID -> its tag, else empty.
inline std::string HexIdTag(const char* p)
{
	uint64_t v = ParseHex(p, 16);
	if ((v >> 32) == 0x00090000) {
		return UserTag((uint32_t)v); // XUID_LIVE_ENABLED_FLAG | account (core/steam.cpp)
	}
	std::string tag = SteamIdTag(v);
	return tag.empty() ? SteamIdTag(SwapBytes(v)) : tag;
}

// Hex runs: ids inside them, at even offsets (they come from byte dumps). Digit-only runs are tried as decimal first.
inline void ScrubNumbers(const std::string& in, std::string* out)
{
	size_t i = 0;
	while (i < in.size()) {
		if (!IsHex(in[i]) || (i > 0 && (isalnum((unsigned char)in[i - 1]) || in[i - 1] == '_') && !(in[i - 1] == 'x' && i >= 2 && in[i - 2] == '0'))) {
			out->push_back(in[i++]);
			continue;
		}
		size_t end = i;
		bool digits = true;
		while (end < in.size() && IsHex(in[end])) {
			digits = digits && in[end] >= '0' && in[end] <= '9';
			end++;
		}
		if (end < in.size() && (isalpha((unsigned char)in[end]) || in[end] == '_')) {
			out->append(in, i, end - i); // part of a word
			i = end;
			continue;
		}
		size_t n = end - i;
		if (digits && n >= 16 && n <= 20) {
			uint64_t v = 0;
			bool fits = true;
			for (size_t k = i; k < end && fits; k++) {
				uint64_t d = (uint64_t)(in[k] - '0');
				fits = v <= (UINT64_MAX - d) / 10;
				v = v * 10 + d;
			}
			std::string tag = fits ? SteamIdTag(v) : std::string();
			if (!tag.empty()) {
				out->append(tag);
				i = end;
				continue;
			}
		}
		size_t at = i;
		while (at < end) {
			if (end - at >= 16 && ((at - i) % 2) == 0) {
				std::string tag = HexIdTag(in.c_str() + at);
				if (!tag.empty()) {
					out->append(tag);
					at += 16;
					continue;
				}
			}
			// an XNADDR's fake MAC: 02 53, then the account little endian (core/net.cpp BuildXnaddr)
			if (end - at >= 12 && ((at - i) % 2) == 0 && in.compare(at, 4, "0253") == 0) {
				uint32_t le = (uint32_t)ParseHex(in.c_str() + at + 4, 8);
				uint32_t account = (le >> 24) | ((le >> 8) & 0xFF00) | ((le << 8) & 0xFF0000) | (le << 24);
				if (account) {
					out->append("0253<").append(UserTag(account)).append(">");
					at += 12;
					continue;
				}
			}
			out->push_back(in[at++]);
		}
		i = end;
	}
}

// Dotted IPv4 addresses (not inside a longer dotted run, such as a version number).
inline void ScrubAddresses(const std::string& in, std::string* out)
{
	size_t i = 0;
	while (i < in.size()) {
		bool start = isdigit((unsigned char)in[i]) && (i == 0 || (!isalnum((unsigned char)in[i - 1]) && in[i - 1] != '.'));
		if (start) {
			unsigned part[4] = {};
			size_t at = i;
			int got = 0;
			for (; got < 4; got++) {
				size_t from = at;
				unsigned v = 0;
				while (at < in.size() && isdigit((unsigned char)in[at]) && at - from < 3) {
					v = v * 10 + (unsigned)(in[at++] - '0');
				}
				if (at == from || v > 255 || (at < in.size() && isdigit((unsigned char)in[at]))) {
					break;
				}
				part[got] = v;
				if (got < 3) {
					if (at >= in.size() || in[at] != '.') {
						break;
					}
					at++;
				}
			}
			bool whole = got == 4 && (at >= in.size() || (!isalnum((unsigned char)in[at]) && !(in[at] == '.' && at + 1 < in.size() && isdigit((unsigned char)in[at + 1]))));
			if (whole) {
				bool keep = part[0] == 127 || (part[0] == 0 && part[1] == 0 && part[2] == 0 && part[3] == 0);
				if (keep) {
					out->append(in, i, at - i);
				}
				else {
					uint8_t bytes[4] = {(uint8_t)part[0], (uint8_t)part[1], (uint8_t)part[2], (uint8_t)part[3]};
					out->append(Tag("ip", bytes, sizeof(bytes)));
				}
				i = at;
				continue;
			}
		}
		out->push_back(in[i++]);
	}
}

inline void ReplaceAll(std::string* s, const std::string& what, const std::string& with, bool anyCase)
{
	if (what.empty()) {
		return;
	}
	size_t at = 0;
	for (;;) {
		size_t found = std::string::npos;
		for (size_t k = at; k + what.size() <= s->size(); k++) {
			if (anyCase ? _strnicmp(s->c_str() + k, what.c_str(), what.size()) == 0 : s->compare(k, what.size(), what) == 0) {
				found = k;
				break;
			}
		}
		if (found == std::string::npos) {
			return;
		}
		s->replace(found, what.size(), with);
		at = found + with.size();
	}
}

// A Linux home folder (Proton logs carry unix paths): /home/<name>/ and \home\<name>\ keep only "<user>".
inline void ScrubHome(std::string* s)
{
	for (const char* home : {"/home/", "\\home\\"}) {
		size_t at = 0;
		while ((at = s->find(home, at)) != std::string::npos) {
			size_t from = at + strlen(home);
			size_t end = s->find_first_of("/\\ \"'", from);
			if (end == std::string::npos) {
				end = s->size();
			}
			if (end > from && s->compare(from, end - from, "<user>") != 0) {
				s->replace(from, end - from, "<user>");
			}
			at = from;
		}
	}
}

// Registers a name to keep out of the log (a persona name, a gamertag, a save folder named after one). Very short
// names are left alone: replacing them would garble ordinary words.
inline void AddName(const std::string& name)
{
	if (name.size() < 3 || name == "Player" || name == "Unknown") {
		return;
	}
	State& s = Get();
	std::lock_guard<std::mutex> lock(s.mutex);
	for (const auto& known : s.names) {
		if (known.first == name) {
			return;
		}
	}
	s.names.emplace_back(name, Tag("name", name.data(), name.size()));
	std::stable_sort(s.names.begin(), s.names.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
}

inline std::string Scrub(const char* message)
{
	State& s = Get();
	std::string text = message;
	ReplaceAll(&text, s.profile, "%USERPROFILE%", true); // before the names: the user folder may be named like the player
	ScrubHome(&text);
	{
		std::lock_guard<std::mutex> lock(s.mutex);
		for (const auto& name : s.names) {
			ReplaceAll(&text, name.first, name.second, false);
		}
	}
	std::string numbers;
	numbers.reserve(text.size());
	ScrubNumbers(text, &numbers);
	std::string out;
	out.reserve(numbers.size());
	ScrubAddresses(numbers, &out);
	return out;
}

}
