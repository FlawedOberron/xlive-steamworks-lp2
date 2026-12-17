// Real UTF-8 <-> UTF-16 conversions for the standalone fuzz build (the game links core/utils.cpp; the fuzzer
// links only the parsers under test, so these two helpers are provided here instead of pulling in utils.cpp).
#include "core/log.h"
#include "core/utils.h"

#include <windows.h>

namespace xls {

// The parsers under test log warnings on rejected input; the fuzzer does not need the log, so swallow it.
void LogWrite(LogLevel, const char*, ...)
{
}

std::wstring Utf8ToWide(const char* s, int n)
{
	int c = MultiByteToWideChar(CP_UTF8, 0, s, n, nullptr, 0);
	std::wstring w(c, 0);
	MultiByteToWideChar(CP_UTF8, 0, s, n, &w[0], c);
	if (n < 0 && c) {
		w.pop_back();
	}
	return w;
}

std::string WideToUtf8(const wchar_t* s, int n)
{
	int c = WideCharToMultiByte(CP_UTF8, 0, s, n, nullptr, 0, nullptr, nullptr);
	std::string u(c, 0);
	WideCharToMultiByte(CP_UTF8, 0, s, n, &u[0], c, nullptr, nullptr);
	if (n < 0 && c) {
		u.pop_back();
	}
	return u;
}

}
