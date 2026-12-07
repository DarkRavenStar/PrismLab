using LongTuple = std::tuple
        <
            std::array<int, 4>,
            std::pair<int, int>
        >;

using Lookup = std::tuple
        <
            core::Handle<MeshRow>,
            core::Handle<MaterialRow>,
            core::Handle<std::pair<int, int>>
        >;

using Short = std::tuple<int, float>;

using Qualified = ns::inner::Wrapper
        <
            int
        >;

using Split = std::tuple
        <
            Aaaa,
            Bbbb,
            Cccc
        >;

static const std::map
        <
            int,
            int
        > g_Map = {};

void Test(int a, int b, int c)
{
    auto value = Make
            <
                int,
                float
            >(1);
    constexpr auto kind = Describe
            <
                core::Handle<MeshRow>,
                core::Handle<MaterialRow>
            >;
    const bool less = a <
        b &&
        c >
        a;
    const bool sum =
        a +
        b;
    const char* text = "Make<";
    // Make< stays a comment
    std::map<int, int> shortList;
}
