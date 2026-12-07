Status Def0(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) &
{
}
Status Def1(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) && noexcept
{
}
Status Def2(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR
{
}
Status Decl0
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & = delete;
void G()
{
    Flags
    (
        a,
        b,
        c,
        d,
        e
    ) &= y;
}
void H()
{
    int x = F
    (
        a,
        b,
        c,
        d,
        e
    ) & y ? b : c;
}
Status Def3(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR [[nodiscard]]
{
}
void K()
{
    int x = F
    (
        a,
        b,
        c,
        d,
        e
    ) & noexcept(g()) ? b : c;
    int z = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{1};
}
Status Def4(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{}
Status Def5(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ return {}; }
Status Def6(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ if (x) {} }
Status Def7(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ {} }
Status Def8(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ try {} catch (...) {} }
void L()
{
    int w = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{[]{ return 1; }()};
}
Status Def9(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ label: { return {}; } }
Status Def10(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ FOREACH(x) { y(); } }
Status Def11(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ [[likely]] { f(); } }
Status Def12(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{
#define X 1
    if (x) { f(); }
}
Status Def13(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ x: {} }
void M()
{
    int v = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{[](int a) { return a; }(1)};
}
void N()
{
    int u = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{ [&]{ if (x) { return 1; } return 2; }() };
}
Status Def14(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ [[likely] /* c */] { return {}; } }
Status Def15(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ [[likely]] if consteval { return; } }
Status Def16(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ done: if consteval { f(); g(); } }
Status Def17(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ __try{} __finally{} }
Status Def18(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ [[x]] SCOPE_EXIT{} }
void P()
{
    int s = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{[=, this]() mutable noexcept { return 1; }()};
}
Status Def19(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ [[x]] noexcept { f(); } }
Status Def20(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ a[0] noexcept { f(); } }
Status Def21(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ a[0] { f(); } }
void Q()
{
    int s = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{ a, ns::Inner{} };
}
void R()
{
    int s = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{ .a = Vec{}, .b = 1 };
}
void S()
{
    int s = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{ [x = a[0]]{ return x; }() };
}
void T()
{
    int s = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{ not []{ return true; }() };
}
void U()
{
    int s = F
    (
        a,
        b,
        c,
        d,
        e
    ) & Type{ a, ::Inner{} };
}
Status Def22(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) & ATTR{ lbl: ::SCOPE{} return [x]{ f(); }(); }
