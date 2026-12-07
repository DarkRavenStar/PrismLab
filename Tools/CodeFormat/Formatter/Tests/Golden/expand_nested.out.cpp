constexpr NamedValue VALUES[] = {
    { "alpha", 1 },
    { "beta", 2 },
};
const Point ORIGIN = { 0, 0 };
const Grid GRID = {
    {
        { 1, 2 },
        { 3, 4 },
    },
};
constexpr f32 WEIGHTS[] = { 0.1f, 0.2f, 0.3f };
const char* NAMES[] = { "a", "b" };
const char* text = "{ { 1 }, { 2 } }";  // { { 1 }, { 2 } } stays a comment
constexpr Item ITEMS[] =
{
    { 1, 2 },
    { 3, 4 }
};
