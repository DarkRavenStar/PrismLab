#define MAKE(x) Build(    \
    x,                    \
    {                     \
        1,                \
        2                 \
    }                     \
)
#define BRACES {
#include <vector>

const char* raw = R"cpp(
Call(
    a
);
Config c = {
    1
};
)cpp";
const char* text = "Call(\n";
char brace = '{';
const char* wide = u8"{ (";
// Call(
//     commented
// );
/* Config c = {
       1
   }; */

template <typename T, int N>
struct Box
{
    std::array<T, N> items{
        T{},
        T{},
    };
    long big = 1'000'000;
};

template <typename T>
auto Wrap(T value)
{
    return Box<T, 2>{
        value,
        value,
    };
}

void Lambdas()
{
    auto add = [](int a, int b)
    {
        return Sum
        (
            a,
            b
        );
    };
    std::sort(v.begin(), v.end(), [&](int a, int b)
    {
        return a < b;
    });
    Outer
    (
        [&]()
        {
            Inner
            (
                1
            );
        },
        Config{
            .x = 1,
        }
    );
    auto p = std::make_unique<Foo>
    (
        1,
        2
    );
}

class Widget final
{
public:
    Widget()
        : m_A{
              1,
              2,
          }
    {
    }
    void Draw() const
    {
    }
};
