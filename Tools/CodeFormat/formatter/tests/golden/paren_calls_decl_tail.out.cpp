Status Dc0(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
);
Status Dc1(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const;
Status Dc2(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) noexcept;
Status Dc3(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) -> int;
Status Dc4(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) = 0;
Status Dc5(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) = default;
Status Dc6(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const -> Foo<a, b>;
void Test()
{
    Call
    (
        first,
        second,
        third,
        fourth,
        fifth
    );
}
