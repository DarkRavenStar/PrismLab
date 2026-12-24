enum class Filter : unsigned char
{
    Nearest,
    Linear,
};

enum Plain
{
    A = 1,
    B, // last
};

Texture t = {
    .name = "x",
    .size = 4,
};

auto nested = Config{
    .items = {
        1,
        2,
    },
    .rows = {
        { 1, 2 },
        { 3, 4 },
    },
};

Texture done = {
    .name = "x",
};

Texture oneLine = { .name = "x", .size = 4 };
int empty[] = {
};

Foo Make()
{
    return {
        1,
        2, // two
    };
}

struct Plain2
{
    int a;
};

void Body()
{
    if (x)
    {
        y = 1;
    }
    auto fn = []()
    {
        return Point{
            1,
            2,
        };
    };
    Use({
        .a = 1,
        .b = 2,
    });
}

namespace n
{
int value = 1;
}
