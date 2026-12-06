#include <vector>

namespace
{
int AlreadyAtTop()
{
    return 1;
}
}  // namespace

// Helper used by Public only.
namespace
{
    int Helper()
    {
        return 2;
    }
}  // namespace

namespace
{
    int Second()
    {
        return 3;
    }
}

// The engine part.
namespace engine::part
{
    int Public();

    int Public()
    {
        return Helper() + Second();
    }

}  // namespace engine::part
