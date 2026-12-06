Pair::Pair(int first, int second)
    : m_First(first)
    , m_Second(second)
{}

Single::Single(int start)
    : m_Value(start)
{}

Mixed::Mixed(int a)
    : Base<int, 2>(a)
    , m_Items{ 1, 2 }
    , ns::Member(3)
{
}

Inline::Inline(int a) : m_A(a), m_B(a) {}

Filled::Filled(int a)
    : m_A(a)
{
    Init();
}

Commented::Commented(int a)
    : m_A(a)
{
    // nothing to do yet
}

Inline2::Inline2(int a)
    : m_A(a)
{ /* nothing */ }

Plain::Plain() {}

class Holder
{
public:
    Holder(int a) {}
    void Run(bool flag)
    {
        for (int item : items) {}
        if (flag) {}
    }
    Held(int a) noexcept
        : m_A(a)
    {}
};
