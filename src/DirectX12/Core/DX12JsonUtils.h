#pragma once

// JSON field escaping and key=value field append helpers.
// Split out of Core/DX12Diagnostics.h; include that umbrella header from existing code.
#include "DX12CoreModels.h"

class DX12JsonUtils
{
public:
	static bool AppendStringField(char *dst, size_t dstSize, const char *name, const char *value)
	{
		char escaped[2048];
		return EscapeString(escaped, sizeof(escaped), value ? value : "") &&
			AppendRawField(dst, dstSize, name, escaped);
	}

	static bool AppendWStringField(
		char *dst, size_t dstSize, const char *name, const wchar_t *value)
	{
		char escaped[2048];
		return EscapeWString(escaped, sizeof(escaped), value ? value : L"") &&
			AppendRawField(dst, dstSize, name, escaped);
	}

	static bool AppendRawField(char *dst, size_t dstSize, const char *name, const char *value)
	{
		if (!dst || !dstSize || !name)
			return false;
		const size_t len = strnlen_s(dst, dstSize);
		if (len == dstSize)
			return false;
		value = value ? value : "0";
		constexpr size_t punctuation = sizeof(",\"\":") - 1;
		const size_t available = dstSize - len - 1;
		const size_t nameSize = strlen(name);
		if (available < punctuation || nameSize > available - punctuation ||
		    strlen(value) > available - punctuation - nameSize)
			return false;
		return sprintf_s(dst + len, dstSize - len, ",\"%s\":%s", name, value) >= 0;
	}

	static bool IsIntegerText(const char *value)
	{
		if (!value || !*value)
			return false;
		if (*value == '-')
			value++;
		if (!*value)
			return false;
		for (; *value; ++value) {
			if (!isdigit(static_cast<unsigned char>(*value)))
				return false;
		}
		return true;
	}


	static bool IsIdentifierKeyChar(char c)
	{
		return isalnum(static_cast<unsigned char>(c)) || c == '_';
	}

	static bool IsSkippablePunctuation(char c)
	{
		return c == ':' || c == ',' || c == ';';
	}

private:
	// Fit whole escape sequences and UTF-8 characters before the closing quote.
	template<class Char, class Encode>
	static bool WriteQuoted(char *dst, size_t capacity, const Char *source, Encode encode)
	{
		if (!dst || capacity == 0)
			return false;
		dst[0] = '\0';
		if (capacity < 3)
			return false;
		char *next = dst;
		*next++ = '"';
		const char *limit = dst + capacity - 2;
		while (source && *source && next < limit) {
			// Most diagnostic text consists of printable ASCII.
			if (*source >= 0x20 && *source < 0x7f && *source != '"' && *source != '\\') {
				*next++ = static_cast<char>(*source++);
				continue;
			}
			char bytes[6];
			const Char *after = source;
			const size_t count = encode(after, bytes);
			if (count > static_cast<size_t>(limit - next))
				break;
			memcpy(next, bytes, count);
			next += count;
			source = after;
		}
		*next++ = '"';
		*next = '\0';
		return !source || !*source;
	}

	static size_t EscapeAscii(unsigned char c, char (&bytes)[6])
	{
		switch (c) {
		case '"': case '\\': bytes[1] = static_cast<char>(c); break;
		case '\b': bytes[1] = 'b'; break;
		case '\f': bytes[1] = 'f'; break;
		case '\n': bytes[1] = 'n'; break;
		case '\r': bytes[1] = 'r'; break;
		case '\t': bytes[1] = 't'; break;
		default:
			if (c >= 0x20) {
				bytes[0] = static_cast<char>(c);
				return 1;
			}
			constexpr char hex[] = "0123456789abcdef";
			memcpy(bytes, "\\u00", 4);
			bytes[4] = hex[c >> 4];
			bytes[5] = hex[c & 15];
			return 6;
		}
		bytes[0] = '\\';
		return 2;
	}

public:
	static bool EscapeString(char *dst, size_t capacity, const char *src)
	{
		return WriteQuoted(dst, capacity, src, [](const char *&input, char (&bytes)[6]) -> size_t {
			const auto c = static_cast<unsigned char>(*input);
			if (c < 0x80)
				return EscapeAscii(static_cast<unsigned char>(*input++), bytes);
			const int width = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
			int available = 1;
			while (available < width && (static_cast<unsigned char>(input[available]) & 0xc0) == 0x80)
				++available;
			const auto second = static_cast<unsigned char>(input[1]);
			if (available == width && c >= 0xc2 && c <= 0xf4 &&
				(c != 0xe0 || second >= 0xa0) && (c != 0xed || second < 0xa0) &&
				(c != 0xf0 || second >= 0x90) && (c != 0xf4 || second < 0x90)) {
				memcpy(bytes, input, width);
				input += width;
				return width;
			}
			++input;
			memcpy(bytes, "\xef\xbf\xbd", 3);
			return 3;
		});
	}

	static bool EscapeWString(char *dst, size_t capacity, const wchar_t *src)
	{
		return WriteQuoted(dst, capacity, src, [](const wchar_t *&input, char (&bytes)[6]) -> size_t {
			const wchar_t c = *input;
			if (c < 0x80)
				return EscapeAscii(static_cast<unsigned char>(*input++), bytes);
			++input;
			uint32_t point = c;
			if (c >= 0xd800 && c <= 0xdfff) {
				if (c <= 0xdbff && *input >= 0xdc00 && *input <= 0xdfff)
					point = 0x10000 + ((c - 0xd800) << 10) + (*input++ - 0xdc00);
				else
					point = 0xfffd;
			}
			const unsigned width = point < 0x800 ? 2 : point < 0x10000 ? 3 : 4;
			for (unsigned i = width - 1; i > 0; --i) {
				bytes[i] = static_cast<char>(0x80 | (point & 0x3f));
				point >>= 6;
			}
			constexpr unsigned char prefix[] = {0, 0, 0xc0, 0xe0, 0xf0};
			bytes[0] = static_cast<char>(prefix[width] | point);
			return width;
		});
	}


	static void AppendLogFieldsFromText(char *dst, size_t dstSize, const char *text)
	{
		if (!dst || dstSize == 0)
			return;

		if (!text)
			text = "";

		char clean[2048];
		strncpy_s(clean, text, _TRUNCATE);
		size_t cleanLen = strlen(clean);
		while (cleanLen > 0 && (clean[cleanLen - 1] == '\n' || clean[cleanLen - 1] == '\r')) {
			clean[--cleanLen] = '\0';
		}

		const char *cursor = clean;
		const char *firstKey = nullptr;
		for (const char *scan = clean; *scan; ++scan) {
			if ((scan == clean || !IsIdentifierKeyChar(*(scan - 1))) && IsIdentifierKeyChar(*scan)) {
				const char *keyEnd = scan;
				while (IsIdentifierKeyChar(*keyEnd))
					keyEnd++;
				if (*keyEnd == '=') {
					firstKey = scan;
					break;
				}
				scan = keyEnd;
				if (!*scan)
					break;
			}
		}
		if (firstKey)
			cursor = firstKey;
		else
			cursor += strlen(cursor);

		char prefix[512] = "";
		if (cursor > clean) {
			size_t prefixLen = static_cast<size_t>(cursor - clean);
			if (prefixLen >= sizeof(prefix))
				prefixLen = sizeof(prefix) - 1;
			memcpy(prefix, clean, prefixLen);
			prefix[prefixLen] = '\0';
			while (prefixLen > 0 && isspace(static_cast<unsigned char>(prefix[prefixLen - 1])))
				prefix[--prefixLen] = '\0';
		}

		bool wroteKeyValue = false;
		bool wroteText = false;
		if (prefix[0]) {
			AppendStringField(dst, dstSize, "text", prefix);
			wroteText = true;
		}

		while (*cursor) {
			while (*cursor && (isspace(static_cast<unsigned char>(*cursor)) ||
				IsSkippablePunctuation(*cursor))) {
				cursor++;
			}
			if (!*cursor)
				break;

			const char *keyStart = cursor;
			while (IsIdentifierKeyChar(*cursor))
				cursor++;
			if (cursor == keyStart || *cursor != '=')
				break;

			char key[64];
			size_t keyLen = static_cast<size_t>(cursor - keyStart);
			if (keyLen >= sizeof(key))
				keyLen = sizeof(key) - 1;
			strncpy_s(key, keyLen + 1, keyStart, keyLen);
			cursor++;

			const char *valueStart = cursor;
			while (*cursor && !isspace(static_cast<unsigned char>(*cursor)))
				cursor++;

			char value[512];
			size_t valueLen = static_cast<size_t>(cursor - valueStart);
			if (valueLen >= sizeof(value))
				valueLen = sizeof(value) - 1;
			strncpy_s(value, valueLen + 1, valueStart, valueLen);

			while (valueLen > 0 && (value[valueLen - 1] == ',' || value[valueLen - 1] == ';')) {
				value[--valueLen] = '\0';
			}

			if (!strcmp(value, "true") || !strcmp(value, "false") || IsIntegerText(value))
				AppendRawField(dst, dstSize, key, value);
			else
				AppendStringField(dst, dstSize, key, value);
			wroteKeyValue = true;
		}

		if (!wroteKeyValue && !wroteText)
			AppendStringField(dst, dstSize, "text", clean);
	}
};
