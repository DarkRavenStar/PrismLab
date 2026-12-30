void Define
(
    int a,
    int b
)
{
}

void Declare
(
    int a,
    int b
);

static Status Report
(
    const Report& report, // the comment stays with its parameter
    u32 flags
) const noexcept
{
    return Check
    (
        report,
        flags
    );
}

Foo::Foo
(
    int a,
    int b
)
    : m_A
    (
        a,
        b
    )
{
}

template <typename T>
auto Convert
(
    const T& value,
    u32 flags
) -> std::map<int, int>
{
    return {};
}

static_assert
(
    sizeof(Foo) == 16,
    "the shader reads 16 bytes"
);

void Control(int value)
{
    if constexpr (
        IS_FAST &&
        IS_SMALL
    )
    {
        Call(value);
    }

    while (
        value > 0 &&
        value < 10
    )
    {
        --value;
    }

    const auto twice = [](
        int number
    )
    {
        return number * 2;
    };
}

// The list is one braced argument, so its braces already stand below the name.
void Fill()
{
    rows.push_back(
    {
        .m_Name = name,
    });
}

void Short(int a, int b)
{
}

void Trail( // comment
    int x
)
{
}
