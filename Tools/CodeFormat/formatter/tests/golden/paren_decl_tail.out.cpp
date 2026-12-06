Status D0
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const;
Status D1
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) noexcept;
Status D2
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const override;
Status D3
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) final;
Status D4
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) volatile;
Status D5
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) = 0;
Status D6
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) = default;
Status D7
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) = delete;
Status D8
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const = 0;
Status D9
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) -> int;
Status D10
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const -> std::string;
Status D11
(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
);
Status B0(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const
{
    return Status();
}
Status B1(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const noexcept
{
    return Status();
}
Status B2(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) -> int
{
    return 1;
}
Status B3(
    const Report& report,
    Allocator allocator,
    u32 flags,
    u32 extra,
    u32 more
) const : m_A(1)
{
}
