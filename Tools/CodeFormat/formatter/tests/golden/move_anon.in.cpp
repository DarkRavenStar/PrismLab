#include <vector>

namespace
{
int AlreadyAtTop()
{
    return 1;
}
}  // namespace

// The engine part.
namespace engine::part
{
    int Public();

    // Helper used by Public only.
    namespace
    {
        int Helper()
        {
            return 2;
        }
    }  // namespace

    int Public()
    {
        return Helper() + Second();
    }

    namespace
    {
        int Second()
        {
            return 3;
        }
    }
}  // namespace engine::part
