Texture t = {
    .a = 1,
    .b = 2,
    .c = 3,
};
Texture u = { .a = 1, .b = 2 };
Camera c = {
    .cursor = { .row = 1, .col = 2 },
    .fov = 45.0f,
};
Camera d = {
    .cursor = {
        .row = 1,
        .col = 2,
        .depth = 3,
    },
    .fov = 45.0f,
};
const float m[4][4] = {
    { 1, 0, 0, 0 },
    { 0, 1, 0, 0 },
    { 0, 0, 1, 0 },
    { 0, 0, 0, 1 },
};
const float n[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
int a[] = { 1, 2, 3, 4, 5 };
void F()
{
    Call(x, {
        .a = 1,
        .b = 2,
        .c = 3,
    });
    Skip(x, { .a = 1,  // note
              .b = 2 });
    Angle t = { .a = std::pair<int, int>(1, 2), .b = 2, .c = 3 };
    return {
        .a = 1,
        .b = 2,
        .c = 3,
    };
}
