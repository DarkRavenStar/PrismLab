// Tools/Lint/Src/TextMatch.h
// The small matching steps the hand-written ports of Tools/Lint.py's regular expressions are built from: a word at an offset,
// \b on either side, a run of whitespace or word characters, a [[attribute]], and a finditer-style loop over the offsets of
// the bytes a pattern can start with (SIMDScan finds them). Every step is bounds-checked: an offset past the end matches
// nothing.

#pragma once

#include <cstddef>
#include <string_view>

#include "CppText.h"
#include "SIMDScan.h"
#include "ToolTypes.h"

namespace prismlint::textmatch
{
	constexpr std::size_t NPOS = std::string_view::npos;

	inline bool StartsAt(std::string_view text, std::size_t at, std::string_view word)
	{
		if (at > text.size())
		{
			return false;
		}

		return text.substr(at).starts_with(word);
	}

	inline bool CharAt(std::string_view text, std::size_t at, char c)
	{
		if (at >= text.size())
		{
			return false;
		}

		return text[at] == c;
	}

	// \b before `at` (the byte at `at` being a word character).
	inline bool BoundaryBefore(std::string_view text, std::size_t at)
	{
		if (at == 0)
		{
			return true;
		}

		const u8 previousByte = static_cast<u8>(text[at - 1]);

		return !IsWord(previousByte);
	}

	// \b after a word that ends at `at`.
	inline bool BoundaryAfter(std::string_view text, std::size_t at)
	{
		if (at >= text.size())
		{
			return true;
		}

		const u8 nextByte = static_cast<u8>(text[at]);

		return !IsWord(nextByte);
	}

	// `word` at `at` followed by \b.
	inline bool WordAt(std::string_view text, std::size_t at, std::string_view word)
	{
		const bool isWordStart = StartsAt(text, at, word);
		const bool isBoundaryAfter = BoundaryAfter(text, at + word.size());

		return isWordStart && isBoundaryAfter;
	}

	inline bool IsSpaceAt(std::string_view text, std::size_t at)
	{
		if (at >= text.size())
		{
			return false;
		}

		const u8 byte = static_cast<u8>(text[at]);

		return IsSpace(byte);
	}

	inline bool IsIdentifierStartAt(std::string_view text, std::size_t at)
	{
		if (at >= text.size())
		{
			return false;
		}

		const u8 byte = static_cast<u8>(text[at]);

		return IsIdentifierStart(byte);
	}

	inline std::size_t SkipSpaces(std::string_view text, std::size_t at)
	{
		while (IsSpaceAt(text, at))
		{
			++at;
		}

		return at;
	}

	inline std::size_t WordEnd(std::string_view text, std::size_t at)
	{
		while (at < text.size())
		{
			const u8 byte = static_cast<u8>(text[at]);
			const bool isWordByte = IsWord(byte);

			if (!isWordByte)
			{
				break;
			}

			++at;
		}

		return at;
	}

	// \[\[[^\]]*\]\] at `at`: the offset just past it, or NPOS.
	inline std::size_t AttributeEnd(std::string_view text, std::size_t at)
	{
		if (!StartsAt(text, at, "[["))
		{
			return NPOS;
		}

		const std::size_t close = text.find(']', at + 2);

		const bool isClosed = StartsAt(text, close, "]]");

		return close != NPOS && isClosed ? close + 2 : NPOS;
	}

	// (?:\[\[[^\]]*\]\]\s*|alignas\s*\([^()]*\)\s*)* at `at`: the offset after the attributes and alignas specifiers.
	inline std::size_t SkipTypeAttributes(std::string_view text, std::size_t at)
	{
		while (true)
		{
			const std::size_t attribute = AttributeEnd(text, at);
			const std::size_t open = SkipSpaces(text, at + 7);
			const std::size_t close = CharAt(text, open, '(') ? text.find_first_of("()", open + 1) : NPOS;
			const bool isAlignas = StartsAt(text, at, "alignas");

			if (attribute != NPOS)
			{
				at = SkipSpaces(text, attribute);
			}
			else if (isAlignas && close != NPOS && text[close] == ')')
			{
				at = SkipSpaces(text, close + 1);
			}
			else
			{
				return at;
			}
		}
	}

	// Python's re.finditer for a pattern whose matches start with one of `firstBytes`: calls match(offset) at each candidate
	// offset; a match returns the offset where it ends (the scan goes on there), a miss NPOS (the scan goes on one further).
	template <class Match>
	void FindAll(std::string_view text, const simdscan::ByteSet& firstBytes, Match&& match)
	{
		std::size_t at = simdscan::FindFirstOf(text, 0, firstBytes);

		while (at < text.size())
		{
			const std::size_t end = match(at);
			const std::size_t next = end == NPOS || end <= at ? at + 1 : end;
			at = simdscan::FindFirstOf(text, next, firstBytes);
		}
	}

	// FindAll for a pattern whose matches start with one of `words`: the candidates are the places a whole word starts (found with
	// SIMD, one pass per word over the whole text), not every byte that a word's first letter could be. Same calls to `match` as
	// FindAll makes where a word starts; the other offsets of FindAll are misses there, so the results are equal.
	template <std::size_t WordCount, class Match>
	void FindAllWords(std::string_view text, const std::string_view (&words)[WordCount], Match&& match)
	{
		std::size_t next[WordCount];
		std::size_t from = 0;

		for (std::size_t i = 0; i < WordCount; ++i)
		{
			next[i] = simdscan::FindSequence(text, 0, words[i]);
		}

		for (;;)
		{
			std::size_t at = text.size();

			for (std::size_t i = 0; i < WordCount; ++i)
			{
				if (next[i] < from)
				{
					next[i] = simdscan::FindSequence(text, from, words[i]);
				}

				at = std::min(at, next[i]);
			}

			if (at >= text.size())
			{
				return;
			}

			const std::size_t end = match(at);
			from = end == NPOS || end <= at ? at + 1 : end;
		}
	}
} // namespace prismlint::textmatch
