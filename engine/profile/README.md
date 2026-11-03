# engine::profile

Zones, frame marks and plots with two back ends: a Chrome-trace JSON writer (always built) and Tracy (optional).

```cpp
#include <profile/Profile.h>

profile::Begin("trace.json");              // start recording (optional capacity: profile::Begin(path, events))
while (running)
{
    PROFILE_ZONE("Frame");                // times the rest of the scope; the name must be a string literal
    Update();
    PROFILE_PLOT("Nodes", nodeCount);     // numeric series
    PROFILE_FRAME();                 // end of frame
}
profile::End();                            // writes trace.json; open in chrome://tracing or ui.perfetto.dev
```

- Not started: a zone costs one atomic load; nothing is recorded.
- Events beyond the capacity (default 262144) are dropped and counted (`profile::DroppedEventCount()`, `droppedEvents` in the JSON).
- Call `profile::End()` when worker threads are idle.
- `-DPROFILE_DISABLE` turns every macro into nothing.

## Tracy (optional, OFF by default)

Configure with `-DENGINE_TRACY_SOURCE_DIR=<Tracy 0.14.1 sources>/public` (the folder holding `TracyClient.cpp`).
Then `engine::profile` builds the Tracy client (`TRACY_ENABLE`), defines `PROFILE_TRACY`, and the macros also call `ZoneScopedN`, `FrameMark`, `TracyPlot`.
Run the Tracy profiler GUI of the same release to view.

The Tracy source folder is passed by path (not committed, not a submodule).
