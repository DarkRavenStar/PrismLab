Status Def0(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) -> std::map<int, int>
{
    return {};
}
Status Def1(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) requires Foo<int, int>
{
}
Status Def2(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const requires std::is_same_v<T, int> && X<a::b>
{
}
Status Def3(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const -> Foo<a, b>
{
}
Status Def4(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) MACRO_ATTR
{
}
Status Def5(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const noexcept(Check<a, b>())
{
}
Status Decl0
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) -> std::map<int, int>;
Status Decl1
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) requires Foo<int, int>;
Status Decl2
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const requires std::is_same_v<T, int> && X<a::b>;
Status Decl3
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const -> Foo<a, b>;
Status Decl4
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) MACRO_ATTR;
