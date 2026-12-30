// LocalStructureQuery.inl - the local StructureQuery: finds the partner of a bracket and the kind of a '{' by scanning only
// around the asked token, so a range run never annotates the whole file. Included by CodeFormat.cpp (shares ClassifyBrace and
// its flags).
//
// It must give the same answers as Annotate. Tests/TestMain.cpp checks that on every golden input and on real corpora
// by comparing range runs with forceFullAnnotate against the default local runs.

namespace
{
	bool IsTrivia(const TokenTable& tokens, u32 i)
	{
		const bool isComment = IsCommentType(tokens.m_Types[i]);

		return isComment || tokens.m_Types[i] == TokenType::PREPROCESSOR;
	}

	bool IsPunctuationCharacter(const SourceText& source, const TokenTable& tokens, u32 i, char c)
	{
		return tokens.m_Types[i] == TokenType::PUNCTUATION &&
			source.m_Text[tokens.m_Offsets[i]] == c;
	}

	u32 FindLocalPartnerBracket(const StructureQuery& query, u32 token)
	{
		const SourceText& source = *query.source;
		const TokenTable& tokens = *query.tokens;

		if (tokens.m_Types[token] != TokenType::PUNCTUATION)
		{
			return INVALID_INDEX;
		}

		const char c = source.m_Text[tokens.m_Offsets[token]];
		char sameBracket = '\0';
		char oppositeBracket = '\0';
		int direction = 1;

		switch (c)
		{
			case '(':
				sameBracket = '(';
				oppositeBracket = ')';
				break;
			case '{':
				sameBracket = '{';
				oppositeBracket = '}';
				break;
			case ')':
				sameBracket = ')';
				oppositeBracket = '(';
				direction = -1;
				break;
			case '}':
				sameBracket = '}';
				oppositeBracket = '{';
				direction = -1;
				break;
			default: return INVALID_INDEX;
		}

		u32 depth = 0;

		for (std::int64_t j = static_cast<std::int64_t>(token) + direction;
			 j >= 0 && j < static_cast<std::int64_t>(tokens.Count());
			 j += direction)
		{
			if (tokens.m_Types[j] != TokenType::PUNCTUATION)
			{
				continue;
			}

			const char character = source.m_Text[tokens.m_Offsets[j]];

			if (character == sameBracket)
			{
				++depth;
			}
			else if (character == oppositeBracket)
			{
				if (depth == 0)
				{
					return static_cast<u32>(j);
				}

				--depth;
			}
		}

		return INVALID_INDEX;
	}

	// The type of the '{' at `open` if this run classified it already, else BRACE_NONE.
	u8 FindClassifiedBrace(const LocalQueryMemo& memo, u32 open)
	{
		const auto at = std::lower_bound(memo.m_OpenBraces.begin(), memo.m_OpenBraces.end(), open);

		const bool isAtEnd = at == memo.m_OpenBraces.end();

		if (isAtEnd || *at != open)
		{
			return StructureTable::BRACE_NONE;
		}

		return memo.m_BraceTypes[static_cast<std::size_t>(at - memo.m_OpenBraces.begin())];
	}

	void AddClassifiedBrace(LocalQueryMemo& memo, u32 open, u8 braceType)
	{
		const auto at = std::lower_bound(memo.m_OpenBraces.begin(), memo.m_OpenBraces.end(), open);
		memo.m_BraceTypes.insert(memo.m_BraceTypes.begin() + (at - memo.m_OpenBraces.begin()), braceType);

		memo.m_OpenBraces.insert(at, open);
	}

	// Where the backward walk over a statement stands: the flags seen so far and how many calls it is inside.
	struct LocalStatementWalk
	{
		u32 m_State = 0;
		u32 m_Depth = 0; // balanced ')' ... '(' crossed
		u32 m_UnmatchedParenCount = 0; // unmatched '(' crossed: the brace sits inside a call
		u32 m_EnclosingBrace = INVALID_INDEX;
	};

	enum class WalkStep
	{
		CONTINUE, // the token belongs to the statement
		BOUNDARY, // the statement starts after this token
		NEEDS_BRACE, // an earlier brace must be classified first
	};

	// The two significant (non-trivia) tokens before the '{' at `open`; INVALID_INDEX for the ones that do not exist.
	void FindTokensBefore(const TokenTable& tokens, u32 open, u32& prev, u32& beforePrev)
	{
		prev = INVALID_INDEX;
		beforePrev = INVALID_INDEX;

		for (std::int64_t j = static_cast<std::int64_t>(open) - 1; j >= 0 && beforePrev == INVALID_INDEX; --j)
		{
			if (IsTrivia(tokens, static_cast<u32>(j)))
			{
				continue;
			}

			(prev == INVALID_INDEX ? prev : beforePrev) = static_cast<u32>(j);
		}
	}

	// The walk meets a '}' at `closing`: a list is part of the statement (skipped by moving `j` to its '{'), a block or an unpaired
	// '}' ends it, and a brace nobody classified yet is reported in `neededBrace`.
	WalkStep StepBackOverClosingBrace
	(
		const StructureQuery& q,
		const LocalQueryMemo& memo,
		u32 closing,
		std::int64_t& j,
		u32& neededBrace
	)
	{
		const u32 openingBrace = FindLocalPartnerBracket(q, closing);

		if (openingBrace == INVALID_INDEX)
		{
			return WalkStep::BOUNDARY;
		}

		const u8 closedType = FindClassifiedBrace(memo, openingBrace);

		if (closedType == StructureTable::BRACE_NONE)
		{
			neededBrace = openingBrace;

			return WalkStep::NEEDS_BRACE;
		}

		if (closedType != StructureTable::BRACE_LIST)
		{
			return WalkStep::BOUNDARY;
		}

		// part of this statement: skip over the list
		j = static_cast<std::int64_t>(openingBrace);

		return WalkStep::CONTINUE;
	}

	// One punctuation token of the backward walk over the statement before a '{'.
	WalkStep StepBackOverPunctuation
	(
		const StructureQuery& q,
		const LocalQueryMemo& memo,
		u32 t,
		std::int64_t& j,
		LocalStatementWalk& walk,
		u32& neededBrace
	)
	{
		switch ((*q.source).m_Text[(*q.tokens).m_Offsets[t]])
		{
			case ')':
				if (walk.m_Depth == 0 && walk.m_UnmatchedParenCount == 0)
				{
					walk.m_State |= FLAG_PAREN_CLOSED;
				}

				++walk.m_Depth;

				return WalkStep::CONTINUE;
			case '(':
				if (walk.m_Depth > 0)
				{
					--walk.m_Depth;
				}
				else
				{
					++walk.m_UnmatchedParenCount;
				}

				return WalkStep::CONTINUE;
			case ';': return walk.m_Depth == 0 && walk.m_UnmatchedParenCount == 0 ? WalkStep::BOUNDARY : WalkStep::CONTINUE;
			case '{': walk.m_EnclosingBrace = t; return WalkStep::BOUNDARY;
			case '}': return StepBackOverClosingBrace(q, memo, t, j, neededBrace);
			default: return WalkStep::CONTINUE;
		}
	}

	// Classifies the '{' at `open`. When that depends on an earlier brace that has no type yet, writes it to `neededBrace`
	// and returns BRACE_NONE: the caller classifies that one first (a loop, so a long table costs no stack).
	u8 ClassifyBraceLocally(const StructureQuery& q, u32 open, u32& neededBrace)
	{
		const LocalQueryMemo& memo = *static_cast<const LocalQueryMemo*>(q.scratch);
		const SourceText& source = *q.source;
		const TokenTable& tokens = *q.tokens;
		u32 prev = INVALID_INDEX;
		u32 beforePrev = INVALID_INDEX;
		FindTokensBefore(tokens, open, prev, beforePrev);

		// Statement state: walk back to the statement start (see Annotate for the forward version).
		LocalStatementWalk walk;

		for (std::int64_t j = static_cast<std::int64_t>(open) - 1; j >= 0; --j)
		{
			const u32 t = static_cast<u32>(j);

			if (IsTrivia(tokens, t))
			{
				continue;
			}

			WalkStep step = WalkStep::CONTINUE;

			if (tokens.m_Types[t] == TokenType::IDENTIFIER)
			{
				walk.m_State |= StatementFlagsForWord(source.m_Text.substr(tokens.m_Offsets[t], tokens.m_Lengths[t]));
			}
			else if (tokens.m_Types[t] == TokenType::PUNCTUATION)
			{
				step = StepBackOverPunctuation(q, memo, t, j, walk, neededBrace);
			}

			if (step == WalkStep::NEEDS_BRACE)
			{
				return StructureTable::BRACE_NONE;
			}

			if (step == WalkStep::BOUNDARY)
			{
				break;
			}
		}

		u32 parent = StructureTable::BRACE_BLOCK;

		const bool hasPrevious = walk.m_EnclosingBrace != INVALID_INDEX && prev != INVALID_INDEX;
		const bool isAfterBrace = hasPrevious ? IsPunctuationCharacter(source, tokens, prev, '{') : false;

		if (isAfterBrace)
		{
			parent = FindClassifiedBrace(memo, walk.m_EnclosingBrace);

			if (parent == StructureTable::BRACE_NONE)
			{
				neededBrace = walk.m_EnclosingBrace;

				return StructureTable::BRACE_NONE;
			}
		}

		return ClassifyBrace(source, tokens, prev, beforePrev, walk.m_State, parent);
	}

	u8 GetLocalBraceType(const StructureQuery& q, u32 open)
	{
		auto& memo = *static_cast<LocalQueryMemo*>(q.scratch);
		const u8 known = FindClassifiedBrace(memo, open);

		if (known != StructureTable::BRACE_NONE)
		{
			return known;
		}

		// A brace only ever depends on earlier braces, so the pending list ends.
		memo.m_PendingBraces.assign(1, open);

		while (!memo.m_PendingBraces.empty())
		{
			const u32 current = memo.m_PendingBraces.back();
			u32 neededBrace = INVALID_INDEX;
			const u8 braceType = ClassifyBraceLocally(q, current, neededBrace);

			if (neededBrace != INVALID_INDEX)
			{
				memo.m_PendingBraces.push_back(neededBrace);
				continue;
			}

			AddClassifiedBrace(memo, current, braceType);
			memo.m_PendingBraces.pop_back();
		}

		return FindClassifiedBrace(memo, open);
	}

	u32 FindFullPartnerBracket(const StructureQuery& q, u32 token)
	{
		return q.annotation->m_PartnerTokens[token];
	}

	u8 GetFullBraceType(const StructureQuery& q, u32 open)
	{
		return q.annotation->m_BraceTypes[open];
	}
} // namespace

StructureQuery MakeFullQuery(const SourceText& source, const TokenTable& tokens, const StructureTable& annotation)
{
	return StructureQuery
	{
		&FindFullPartnerBracket,
		&GetFullBraceType,
		&source,
		&tokens,
		&annotation,
		nullptr,
	};
}

StructureQuery MakeLocalQuery(const SourceText& source, const TokenTable& tokens, LocalQueryMemo& scratch)
{
	scratch.m_OpenBraces.clear();
	scratch.m_BraceTypes.clear();

	return StructureQuery
	{
		&FindLocalPartnerBracket,
		&GetLocalBraceType,
		&source,
		&tokens,
		nullptr,
		&scratch,
	};
}
