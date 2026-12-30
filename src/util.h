// 文字コード変換などの小さな共通関数
#pragma once
#include <windows.h>
#include <string>

inline std::wstring to_wide(const std::string& s) {
	if (s.empty()) return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
	return w;
}

inline std::string to_utf8(const wchar_t* w, int len = -1) {
	if (!w) return {};
	if (len < 0) len = (int)wcslen(w);
	if (len == 0) return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
	std::string s(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, len, s.data(), n, nullptr, nullptr);
	return s;
}

inline std::string to_utf8(const std::wstring& w) {
	return to_utf8(w.data(), (int)w.size());
}

// 不正なUTF-8が混ざっていてもJSON化で例外にならないように正規化する
inline std::string sanitize_utf8(const char* s) {
	if (!s) return {};
	int len = (int)strlen(s);
	if (len == 0) return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);
	std::wstring w(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s, len, w.data(), n);
	return to_utf8(w);
}
