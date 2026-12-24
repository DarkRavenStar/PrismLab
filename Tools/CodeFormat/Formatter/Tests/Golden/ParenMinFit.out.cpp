// paren-own-line needs both: five or more items AND the joined line past the column limit (120 here).
// Joined, the aligned CallWithALongName is 122 columns, so it moves; the other aligned Call fits and stays.
Status Broken(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
);
Status Crowded
(
    const ReportWithAVeryLongTypeName& reportWithALongName,
    AllocatorWithALongName allocatorWithALongName,
    u32 flags,
    u32 extra,
    u32 more
);

void Test()
{
    Call(
        first,
        second,
        third,
        fourth,
        fifth
    );
    Call(first, second, third,
         fourth, fifth);
    CallWithALongName
    (
        firstArgumentWithALongName,
        secondArgumentWithALongName,
        thirdArgumentWithALongName,
        fourth,
        fifth
    );
    CallWithALongName
    (
        firstArgumentWithALongName,
        secondArgumentWithALongName,
        thirdArgumentWithALongName,
        fourth,
        fifth
    );
    Call
    (
        first,  // a comment inside keeps the list as written by the other rules
        second,
        third,
        fourth,
        fifth
    );
    int counterWithAVeryLongNameThatFillsTheLineAlmostCompletelyAndThenSomeMore = 0; Call(
        first,
        second,
        third,
        fourth,
        fifth
    );
}
