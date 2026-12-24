#pragma once

namespace gfx
{
struct Rect
{
    int x = 0;
    int y = 0;
    int w = 0;
};

struct Texture
{
    const char* debugName = nullptr;
    int width = 0;
    Rect rect;
    int height = 0;
    bool renderTarget = false;
};

template <typename T>
struct Box
{
    T value{};
    int count = 0;
    bool valid = false;
};

using Tex = Texture;

void CreateTexture(int device, const Texture& desc);
int Counter();
}  // namespace gfx

#define MAKE_TEXTURE(...) gfx::Texture{ __VA_ARGS__ }
