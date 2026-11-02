// local.inl - the local Query: answers "partner bracket" and "kind of this '{'" by scanning only around the asked token,
// so a range run never annotates the whole file. Included by codeformat.cpp (shares ClassifyBrace and its flags).
//
// It must give the same answers as Annotate. tests/test_main.cpp checks that on every golden input and on real corpora
// by comparing range runs with forceFullAnnotate against the default local runs.

namespace
{
bool IsNoise(const TokenArray& tokens, u32 i)
{
    return IsComment(tokens.kind[i]) || tokens.kind[i] == Kind::Preproc;
}

bool IsPunctChar(const Source& source, const TokenArray& tokens, u32 i, char c)
{
    return tokens.kind[i] == Kind::Punct && source.text[tokens.offset[i]] == c;
}

u32 LocalMatchImpl(const Query& q, u32 token)
{
    const Source& source = *q.source;
    const TokenArray& tokens = *q.tokens;
    if (tokens.kind[token] != Kind::Punct)
    {
        return NONE;
    }
    const char c = source.text[tokens.offset[token]];
    char same = '\0';
    char other = '\0';
    int step = 1;
    switch (c)
    {
        case '(':
            same = '(';
            other = ')';
            break;
        case '{':
            same = '{';
            other = '}';
            break;
        case ')':
            same = ')';
            other = '(';
            step = -1;
            break;
        case '}':
            same = '}';
            other = '{';
            step = -1;
            break;
        default:
            return NONE;
    }
    u32 depth = 0;
    for (std::int64_t j = static_cast<std::int64_t>(token) + step;
         j >= 0 && j < static_cast<std::int64_t>(tokens.Count());
         j += step)
    {
        if (tokens.kind[j] != Kind::Punct)
        {
            continue;
        }
        const char d = source.text[tokens.offset[j]];
        if (d == same)
        {
            ++depth;
        }
        else if (d == other)
        {
            if (depth == 0)
            {
                return static_cast<u32>(j);
            }
            --depth;
        }
    }
    return NONE;
}

u8 LocalBraceKindImpl(const Query& q, u32 open);

u8 LocalClassify(const Query& q, u32 open)
{
    const Source& source = *q.source;
    const TokenArray& tokens = *q.tokens;
    // The two significant tokens before '{'.
    u32 prev = NONE;
    u32 beforePrev = NONE;
    for (std::int64_t j = static_cast<std::int64_t>(open) - 1; j >= 0 && beforePrev == NONE; --j)
    {
        if (IsNoise(tokens, static_cast<u32>(j)))
        {
            continue;
        }
        (prev == NONE ? prev : beforePrev) = static_cast<u32>(j);
    }
    // Statement state: walk back to the statement start (see Annotate for the forward version).
    u32 state = 0;
    u32 depth = 0;  // balanced ')' ... '(' crossed
    u32 inside = 0;  // unmatched '(' crossed: the brace sits inside a call
    u32 enclosing = NONE;
    for (std::int64_t j = static_cast<std::int64_t>(open) - 1; j >= 0; --j)
    {
        const u32 t = static_cast<u32>(j);
        if (IsNoise(tokens, t))
        {
            continue;
        }
        bool boundary = false;
        if (tokens.kind[t] == Kind::Identifier)
        {
            const std::string_view word = source.text.substr(tokens.offset[t], tokens.length[t]);
            if (IsTypeKeyword(word))
            {
                state |= FLAG_TYPE_KEYWORD;
            }
            else if (word.size() == 4 && word == "enum")
            {
                state |= FLAG_TYPE_KEYWORD | FLAG_ENUM_KEYWORD;
            }
        }
        else if (tokens.kind[t] == Kind::Punct)
        {
            switch (source.text[tokens.offset[t]])
            {
                case ')':
                    if (depth == 0 && inside == 0)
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
                        ++inside;
                    }
                    break;
                case ';':
                    boundary = depth == 0 && inside == 0;
                    break;
                case '{':
                    enclosing = t;
                    boundary = true;
                    break;
                case '}':
                {
                    const u32 openOfThis = LocalMatchImpl(q, t);
                    if (openOfThis != NONE && LocalBraceKindImpl(q, openOfThis) == Annotation::BRACE_LIST)
                    {
                        j = static_cast<std::int64_t>(openOfThis);  // part of this statement: skip over the list
                    }
                    else
                    {
                        boundary = true;
                    }
                    break;
                }
                default:
                    break;
            }
        }
        if (boundary)
        {
            break;
        }
    }
    u32 parent = Annotation::BRACE_BLOCK;
    if (enclosing != NONE && prev != NONE && IsPunctChar(source, tokens, prev, '{'))
    {
        parent = LocalBraceKindImpl(q, enclosing);
    }
    return ClassifyBrace(source, tokens, prev, beforePrev, state, parent);
}

u8 LocalBraceKindImpl(const Query& q, u32 open)
{
    auto& scratch = *static_cast<LocalScratch*>(q.scratch);
    for (std::size_t i = 0; i < scratch.memoOpen.size(); ++i)
    {
        if (scratch.memoOpen[i] == open)
        {
            return scratch.memoKind[i];
        }
    }
    const u8 kind = LocalClassify(q, open);
    scratch.memoOpen.push_back(open);
    scratch.memoKind.push_back(kind);
    return kind;
}

u32 FullMatchImpl(const Query& q, u32 token)
{
    return q.annotation->match[token];
}

u8 FullBraceKindImpl(const Query& q, u32 open)
{
    return q.annotation->braceKind[open];
}
}  // namespace

Query MakeFullQuery(const Source& source, const TokenArray& tokens, const Annotation& annotation)
{
    return Query{ &FullMatchImpl, &FullBraceKindImpl, &source, &tokens, &annotation, nullptr };
}

Query MakeLocalQuery(const Source& source, const TokenArray& tokens, LocalScratch& scratch)
{
    scratch.memoOpen.clear();
    scratch.memoKind.clear();
    return Query{ &LocalMatchImpl, &LocalBraceKindImpl, &source, &tokens, nullptr, &scratch };
}
