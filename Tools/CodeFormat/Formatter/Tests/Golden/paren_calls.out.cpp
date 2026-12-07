void Wrapped(
    int first,
    int second
);

void LambdaDefault
(
    Callback callback = [](int value)
    {
        return value;
    }
);

void Test()
{
    Call
    (
        first,
        second
    );
    std::sort
    (
        first,
        second
    );
    Engine::Log::Write
    (
        first,
        second
    );
    const char* text = "Call( stays a string";
    // Call( stays a comment
    MACRO(Call
    (
        first,
        second
    ));
}
