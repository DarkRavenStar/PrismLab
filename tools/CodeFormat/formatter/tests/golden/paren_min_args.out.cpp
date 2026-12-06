Status Short(
    const Report& report,
    Allocator allocator
);
Status Crowded
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
);
Status Defined(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
)
{
    return Status();
}

void Test()
{
    Call(
        first,
        second,
        third,
        fourth
    );
    Call
    (
        first,
        second,
        third,
        fourth,
        fifth
    );
    Call(
        first,
        Make<int, int, int>(x),
        third
    );
    ns::Run
    (
        first,
        Make<int, int, int>(x),
        third,
        fourth,
        fifth
    );
    Call(first, second, third, fourth, fifth);
    LOG
    (
        "a,b",
        "c",
        "d(e,f)",
        'x',
        ',',
        first,
        second,
        third
    );
    Call(first, second, third,
         fourth);
}
