namespace engine
{
    struct Settings
    {
        int size;
    };

    namespace
    {
        int Twice(const Settings& settings)
        {
            return settings.size * 2;
        }
    }  // namespace
}  // namespace engine

namespace other
{
    int Public();

    namespace
    {
        int Triple(const engine::Settings& settings)
        {
            return settings.size * 3;
        }
    }  // namespace
}  // namespace other
