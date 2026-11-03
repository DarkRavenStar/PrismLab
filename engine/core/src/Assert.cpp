// engine/core/src/Assert.cpp
// Default assert handler (log, then abort) and the replaceable handler slot.
#include <cstdlib>

#include <core/Assert.h>
#include <core/Log.h>

namespace core
{
namespace
{
void DefaultAssertHandler(const char* expression, const char* message, const char* file, int line)
{
    CORE_LOG_ERROR
    (
        "%s:%d: assertion failed: %s%s%s",
        file,
        line,
        expression,
        message ? " - " : "",
        message ? message : ""
    );
    std::abort();
}

AssertHandler g_AssertHandler = DefaultAssertHandler;
}  // namespace

AssertHandler SetAssertHandler(AssertHandler handler)
{
    AssertHandler previous = g_AssertHandler;
    g_AssertHandler = handler ? handler : DefaultAssertHandler;
    return previous;
}

void ReportAssertFailure(const char* expression, const char* message, const char* file, int line)
{
    g_AssertHandler(expression, message, file, line);
}
}  // namespace core
