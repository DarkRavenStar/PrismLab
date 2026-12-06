template <typename T>
concept HasValue = requires(const T& value)
{
    value.Get();
};

#define REQUIRE_BODY requires(x) { x; }
const char* text = "requires(value) {";
template <typename T>
concept OneLine = requires(T value)
{
    value.Get();
};
template <typename T>
concept TwoStatements = requires(T value)
{
    value.Get();
    typename T::Item;
};
template <typename T>
concept Compound = requires(T value)
{
    { value.Get() } -> std::same_as<int>;
};
template <typename T>
concept Commented = requires(T value) { value.Get(); /* why */ };
template <typename T>
concept Empty = requires(T value) {};
template <typename T>
void Constrained(T value) requires(sizeof(T) > 1)
{
}
template <typename T>
void AdHoc(T value)
    requires requires(T t)
    {
        t.Get();
    }
{
}
