// document.cpp - a document kept between editor requests: incremental re-lex after an edit and range formatting that
// never annotates the whole file.
#include <algorithm>
#include <cstring>

#include "codeformat.hpp"

namespace codeformat
{
namespace
{
// Index of the first token whose end is >= `offset` (tokens are sorted by offset and do not overlap).
u32 FirstTokenEndingAtOrAfter(const TokenArray& tokens, u32 offset)
{
    u32 lo = 0;
    u32 hi = tokens.Count();
    while (lo < hi)
    {
        const u32 mid = lo + (hi - lo) / 2;
        if (tokens.offset[mid] + tokens.length[mid] < offset)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return lo;
}

// Index of the token that starts exactly at `offset`, or NONE.
u32 TokenStartingAt(const TokenArray& tokens, u32 from, u32 offset)
{
    u32 lo = from;
    u32 hi = tokens.Count();
    while (lo < hi)
    {
        const u32 mid = lo + (hi - lo) / 2;
        if (tokens.offset[mid] < offset)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return (lo < tokens.Count() && tokens.offset[lo] == offset) ? lo : NONE;
}

struct Resync
{
    const TokenArray* old;
    u32 firstOld;        // search start in the old tokens
    u32 newSuffixStart;  // first byte of the unchanged tail, new coordinates
    std::int64_t delta;  // new offset - old offset for the unchanged tail
    u32 found = NONE;    // old token index where the old and new tokens line up again
    u32 mid = NONE;      // scratch index of the equal token
};

bool StopWhenResynced(void* context, const TokenArray& lexed, u32 index)
{
    Resync& r = *static_cast<Resync*>(context);
    if (lexed.offset[index] < r.newSuffixStart)
    {
        return false;
    }
    const u32 oldOffset = static_cast<u32>(static_cast<std::int64_t>(lexed.offset[index]) - r.delta);
    const u32 j = TokenStartingAt(*r.old, r.firstOld, oldOffset);
    if (j == NONE || r.old->length[j] != lexed.length[index] || r.old->kind[j] != lexed.kind[index])
    {
        return false;
    }
    r.found = j;
    r.mid = index;
    return true;
}

// Moves tokens [from, from + n) to `to` applying the shifts; handles overlap by choosing the copy direction.
void MoveTail(TokenArray& t, u32 from, u32 to, u32 n, std::int64_t offsetShift, std::int64_t lineShift)
{
    if (n == 0)
    {
        return;
    }
    std::memmove(&t.kind[to], &t.kind[from], n * sizeof(Kind));
    std::memmove(&t.length[to], &t.length[from], n * sizeof(u32));
    auto shift = [&](Column<u32>& column, std::int64_t by)
    {
        if (to > from)
        {
            for (u32 i = n; i-- > 0;)
            {
                column[to + i] = static_cast<u32>(static_cast<std::int64_t>(column[from + i]) + by);
            }
        }
        else
        {
            for (u32 i = 0; i < n; ++i)
            {
                column[to + i] = static_cast<u32>(static_cast<std::int64_t>(column[from + i]) + by);
            }
        }
    };
    shift(t.offset, offsetShift);
    shift(t.line, lineShift);
    shift(t.endLine, lineShift);
}
} // namespace

void Document::Set(std::string newText)
{
    text = std::move(newText);
    Lex(text, tokens);
    ++version;
}

void Document::Apply(u32 offset, u32 removeLength, std::string_view insert)
{
    ++version;
    if (tokens.Count() == 0 || offset > text.size())
    {
        text.replace(std::min<std::size_t>(offset, text.size()), removeLength, insert);
        Lex(text, tokens);
        return;
    }
    // Restart one token before the first token that touches the edit: an appended character can extend it.
    u32 k = FirstTokenEndingAtOrAfter(tokens, offset);
    k = k > 0 ? k - 1 : 0;
    k = std::min(k, tokens.Count() - 1);
    const u32 startOffset = tokens.offset[k];
    const u32 startLine = tokens.line[k];

    text.replace(offset, removeLength, insert);
    const std::int64_t delta = static_cast<std::int64_t>(insert.size()) - static_cast<std::int64_t>(removeLength);

    std::size_t back = startOffset;
    while (back > 0 && (text[back - 1] == ' ' || text[back - 1] == '\t' || text[back - 1] == '\r'))
    {
        --back;
    }
    const bool atLineStart = back == 0 || text[back - 1] == '\n';

    scratch.Clear();
    scratch.Reserve(64);
    Resync resync{ &tokens, k, offset + static_cast<u32>(insert.size()), delta };
    LexFrom(text, startOffset, startLine, atLineStart, scratch, &StopWhenResynced, &resync);

    const u32 oldCount = tokens.Count();
    const u32 midCount = resync.found != NONE ? resync.mid : scratch.Count(); // the equal token stays an old one
    const u32 tailFrom = resync.found != NONE ? resync.found : oldCount;
    const u32 tailCount = oldCount - tailFrom;
    const std::int64_t lineShift =
        resync.found != NONE ? static_cast<std::int64_t>(scratch.line[resync.mid]) - tokens.line[resync.found] : 0;
    const u32 newCount = k + midCount + tailCount;
    tokens.count = oldCount;
    tokens.Reserve(std::max<std::size_t>(newCount + 16, tokens.kind.capacity));
    MoveTail(tokens, tailFrom, k + midCount, tailCount, delta, lineShift);
    for (u32 i = 0; i < midCount; ++i)
    {
        tokens.kind[k + i] = scratch.kind[i];
        tokens.offset[k + i] = scratch.offset[i];
        tokens.length[k + i] = scratch.length[i];
        tokens.line[k + i] = scratch.line[i];
        tokens.endLine[k + i] = scratch.endLine[i];
    }
    tokens.count = newCount;
}

void Document::FormatRange(const Options& options, Workspace& work, EditArray& edits) const
{
    Source source{ text, "\n" };
    const std::size_t firstBreak = text.find('\n');
    if (firstBreak != std::string_view::npos && firstBreak > 0 && text[firstBreak - 1] == '\r')
    {
        source.eol = "\r\n";
    }
    edits.Clear();
    const TokenScope scope = ScopeForRanges(tokens, options);
    const Query query = MakeLocalQuery(source, tokens, work.local);
    for (std::size_t i = 0; i < PassCount(); ++i)
    {
        const PassInfo& pass = PassAt(i);
        if (options.*(pass.enabled))
        {
            pass.run(source, tokens, query, scope, edits, options);
        }
    }
    // Keep only edits on the requested lines, sorted by offset (stable, so equal offsets keep their pass order).
    auto& order = work.order;
    order.clear();
    for (u32 e = 0; e < edits.Count(); ++e)
    {
        bool inRange = options.ranges.empty();
        for (const LineRange& range : options.ranges)
        {
            inRange = inRange || (edits.line[e] >= range.first && edits.line[e] <= range.last);
        }
        if (inRange)
        {
            order.push_back(e);
        }
    }
    std::stable_sort
    (
        order.begin(),
        order.end(),
        [&](u32 a, u32 b)
        {
            return edits.offset[a] < edits.offset[b];
        }
    );
    EditArray sorted;
    for (const u32 e : order)
    {
        sorted.Add
        (
            edits.offset[e],
            edits.remove[e],
            edits.line[e],
            std::string_view(edits.textPool).substr(edits.textBegin[e], edits.textLength[e])
        );
    }
    edits = std::move(sorted);
}
} // namespace codeformat
