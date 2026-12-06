// LocalStructureQuery.inl - the local Query: answers "partner bracket" and "kind of this '{'" by scanning only around the asked token,
// so a range run never annotates the whole file. Included by CodeFormat.cpp (shares ClassifyBrace and its flags).
//
// It must give the same answers as Annotate. tests/test_main.cpp checks that on every golden input and on real corpora
// by comparing range runs with forceFullAnnotate against the default local runs.

namespace
{
bool IsTrivia(const TokenTable& tokens, u32 i)
{
    return IsCommentType(tokens.m_Types[i]) || tokens.m_Types[i] == TokenType::PREPROCESSOR;
}

bool IsPunctuationCharacter(const SourceText& source, const TokenTable& tokens, u32 i, char c)
{
    return tokens.m_Types[i] == TokenType::PUNCTUATION && source.m_Text[tokens.m_Offsets[i]] == c;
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
        default:
            return INVALID_INDEX;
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
    if (at == memo.m_OpenBraces.end() || *at != open)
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

// Classifies the '{' at `open`. When that depends on an earlier brace that has no type yet, writes it to `neededBrace`
// and returns BRACE_NONE: the caller classifies that one first (a loop, so a long table costs no stack).
u8 ClassifyBraceLocally(const StructureQuery& q, u32 open, u32& neededBrace)
{
    const LocalQueryMemo& memo = *static_cast<const LocalQueryMemo*>(q.scratch);
    const SourceText& source = *q.source;
    const TokenTable& tokens = *q.tokens;
    // The two significant tokens before '{'.
    u32 prev = INVALID_INDEX;
    u32 beforePrev = INVALID_INDEX;
    for (std::int64_t j = static_cast<std::int64_t>(open) - 1; j >= 0 && beforePrev == INVALID_INDEX; --j)
    {
        if (IsTrivia(tokens, static_cast<u32>(j)))
        {
            continue;
        }
        (prev == INVALID_INDEX ? prev : beforePrev) = static_cast<u32>(j);
    }
    // Statement state: walk back to the statement start (see Annotate for the forward version).
    u32 state = 0;
    u32 depth = 0;  // balanced ')' ... '(' crossed
    u32 unmatchedParenCount = 0;  // unmatched '(' crossed: the brace sits inside a call
    u32 enclosingBrace = INVALID_INDEX;
    for (std::int64_t j = static_cast<std::int64_t>(open) - 1; j >= 0; --j)
    {
        const u32 t = static_cast<u32>(j);
        if (IsTrivia(tokens, t))
        {
            continue;
        }
        bool isStatementBoundary = false;
        if (tokens.m_Types[t] == TokenType::IDENTIFIER)
        {
            const std::string_view word = source.m_Text.substr(tokens.m_Offsets[t], tokens.m_Lengths[t]);
            if (IsTypeKeyword(word))
            {
                state |= FLAG_TYPE_KEYWORD;
            }
            else if (word.size() == 4 && word == "enum")
            {
                state |= FLAG_TYPE_KEYWORD | FLAG_ENUM_KEYWORD;
            }
        }
        else if (tokens.m_Types[t] == TokenType::PUNCTUATION)
        {
            switch (source.m_Text[tokens.m_Offsets[t]])
            {
                case ')':
                    if (depth == 0 && unmatchedParenCount == 0)
                    {
                        state |= FLAG_PAREN_CLOSED;
                    }
                    ++depth;
                    break;
                case '(':
                    if (depth > 0)
                    {
                        --depth;
                    }
                    else
                    {
                        ++unmatchedParenCount;
                    }
                    break;
                case ';':
                    isStatementBoundary = depth == 0 && unmatchedParenCount == 0;
                    break;
                case '{':
                    enclosingBrace = t;
                    isStatementBoundary = true;
                    break;
                case '}':
                {
                    const u32 openingBrace = FindLocalPartnerBracket(q, t);
                    if (openingBrace == INVALID_INDEX)
                    {
                        isStatementBoundary = true;
                        break;
                    }
                    const u8 closedType = FindClassifiedBrace(memo, openingBrace);
                    if (closedType == StructureTable::BRACE_NONE)
                    {
                        neededBrace = openingBrace;
                        return StructureTable::BRACE_NONE;
                    }
                    if (closedType == StructureTable::BRACE_LIST)
                    {
                        j = static_cast<std::int64_t>(openingBrace);  // part of this statement: skip over the list
                    }
                    else
                    {
                        isStatementBoundary = true;
                    }
                    break;
                }
                default:
                    break;
            }
        }
        if (isStatementBoundary)
        {
            break;
        }
    }
    u32 parent = StructureTable::BRACE_BLOCK;
    if (enclosingBrace != INVALID_INDEX && prev != INVALID_INDEX && IsPunctuationCharacter(source, tokens, prev, '{'))
    {
        parent = FindClassifiedBrace(memo, enclosingBrace);
        if (parent == StructureTable::BRACE_NONE)
        {
            neededBrace = enclosingBrace;
            return StructureTable::BRACE_NONE;
        }
    }
    return ClassifyBrace(source, tokens, prev, beforePrev, state, parent);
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
}  // namespace

StructureQuery MakeFullQuery(const SourceText& source, const TokenTable& tokens, const StructureTable& annotation)
{
    return StructureQuery{ &FindFullPartnerBracket, &GetFullBraceType, &source, &tokens, &annotation, nullptr };
}

StructureQuery MakeLocalQuery(const SourceText& source, const TokenTable& tokens, LocalQueryMemo& scratch)
{
    scratch.m_OpenBraces.clear();
    scratch.m_BraceTypes.clear();
    return StructureQuery{ &FindLocalPartnerBracket, &GetLocalBraceType, &source, &tokens, nullptr, &scratch };
}
