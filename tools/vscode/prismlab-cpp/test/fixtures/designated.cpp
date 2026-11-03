#include "shapes.h"

namespace app
{
struct FormatOptions
{
    int first = 0;
    int second = 0;
    int third = 0;
};
}  // namespace app

void Plain()
{
    app::FormatOptions a = {
        .first = 1,
        .third = 3,
    };
}

void CrossHeaderAlias()
{
    gfx::Tex t{ .width = 4, .debugName = "late" };
}

void Template()
{
    gfx::Box<int> b = { .count = 2, .value = 7 };
}

void Nested()
{
    gfx::Texture t = {
        .height = 2,
        .rect = { .y = 1, .x = 3 },
        .width = 5,
    };
}

void CallArgument()
{
    gfx::CreateTexture(0, { .height = 1, .width = 2 });
}

void Macro()
{
    gfx::Texture t = MAKE_TEXTURE(.height = 1, .width = 2);
}

void SideEffects()
{
    app::FormatOptions a = {
        .third = gfx::Counter(),
        .first = gfx::Counter(),
    };
}

void PureReorder()
{
    app::FormatOptions a = {
        .third = 3, // keep with third
        .first = static_cast<int>(1.5),
        // leading comment of second
        .second = sizeof(int),
    };
}

void Completion()
{
    app::FormatOptions a = {
        .first = 1,
        .
    };
}
