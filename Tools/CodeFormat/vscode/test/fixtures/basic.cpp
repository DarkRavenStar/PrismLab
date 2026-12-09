namespace gfx
{
struct Rect
{
    int x = 0;
    int y = 0;
};
struct Texture
{
    const char* debugName = nullptr;
    int width = 0;
    Rect rect;
    int height = 0;
};
using Tex = Texture;
void CreateTexture(int device, const Texture& desc);
}

int main()
{
    gfx::Texture a = {
        .debugName = "a",
        .width = 3,
    };
    gfx::Tex b{ .width = 1 };
    gfx::CreateTexture(0, { .width = 2 });
    return 0;
}
