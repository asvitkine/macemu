// ascii_ctype.h - Locale-independent, char-safe ASCII character helpers
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef ASCII_CTYPE_H
#define ASCII_CTYPE_H

inline constexpr bool IsAsciiSpace(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

inline constexpr bool IsAsciiAlpha(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

inline constexpr bool IsAsciiDigit(char c)
{
	return c >= '0' && c <= '9';
}

inline constexpr bool IsAsciiXDigit(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

inline constexpr char AsciiToLower(char c)
{
	return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline constexpr char AsciiToUpper(char c)
{
	return (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
}

#endif // ASCII_CTYPE_H
