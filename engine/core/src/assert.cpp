// engine/core/src/assert.cpp
// Default assert handler (log, then abort) and the replaceable handler slot.
#include <cstdlib>

#include <core/assert.h>
#include <core/log.h>

namespace core
{
namespace
{
void DefaultHandler(const char* expression, const char* message, const char* file, int line)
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

AssertHandler g_Handler = DefaultHandler;
}  // namespace

AssertHandler SetAssertHandler(AssertHandler handler)
{
    AssertHandler previous = g_Handler;
    g_Handler = handler ? handler : DefaultHandler;
    return previous;
}

void AssertFail(const char* expression, const char* message, const char* file, int line)
{
    g_Handler(expression, message, file, line);
}
}  // namespace core
