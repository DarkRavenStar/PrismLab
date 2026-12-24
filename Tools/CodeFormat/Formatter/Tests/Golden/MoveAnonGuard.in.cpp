namespace engine
{
#if defined(_WIN32)
    namespace
    {
        int Windows();
    }  // namespace
#endif
}  // namespace engine

namespace other
{
    namespace
    {
#ifdef A
        int Guarded();
    }  // namespace
#endif
}  // namespace other

namespace third
{
    namespace
    {
#ifdef A
        int Inside();
#endif
    }  // namespace
}  // namespace third
