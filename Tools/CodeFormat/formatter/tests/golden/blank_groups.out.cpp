void Test()
{
    Call(
        first,
        second
    );

    int x = 1;
    auto lambda = [](int v)
    {
        return v;
    };

    use(lambda);
    Call(
        a
    );

    // describes the next call
    Next();
    Last(
        a
    );
}

void Other()
{
    Call(
        a
    );

    keep();
    OneLine(a);
    other();
    int y = Value(
        a
    ) + 1;
    use(y);
    Done(
        a
    );
}

void BracelessElse(bool condition)
{
    if (condition)
        Call(
            a,
            b
        );
    else
        Other(
            a,
            b
        );

    after();
}

struct Widget
{
    void Method(
        int a,
        int b
    );
    int m_Value;
};
const char* s = "Call(\n);";
