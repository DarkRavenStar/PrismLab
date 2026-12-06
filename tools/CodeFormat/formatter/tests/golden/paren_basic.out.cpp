void Run(Device& device)
{
    Texture shadowMap = createTexture
    (
        device,
        {
            .debugName = "ShadowMap",
            .width = 2048,
        }
    );
    Make<int>
    (
        1,
        2
    );
    return Compute
    (
        a,
        Inner
        (
            b,
            c
        )
    );
    if (
        a &&
        b
    )
    {
        Call(x);
    }
    obj.Method
    (
        first,
        second
    ).Chain();
    Empty(
    );
    Same(line, args);
}

// Definitions and declarations keep their shape.
void Define(
    int a,
    int b
)
{
}

void Declare
(
    int a,
    int b
) const;

Foo::Foo(
    int a
)
    : m_A(a)
{
}

// '(' not last on its line, so nothing moves.
Call(first,
     second
);
Trail( // comment
    x
);
