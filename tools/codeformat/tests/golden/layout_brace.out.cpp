const X shadowDesc =
{
    .debugName = "ShadowMap",
    .width = 2048,
};
const Y inlineDesc = { .a = 1 };
Camera c =
{
    .cursor =
    {
        .row = 1,
        .col = 2,
    },
    .fov = 45.0f,
};
Y f()
{
    return
    {
        .a = 1,
        .b = 2,
    };
}
bool Same(int a, int b)
{
    return a == b;
}
const Z already =
{
    .a = 1,
};
